#include "../scene/gpuscenevk.hpp"
#include "framedriver.hpp"
#include "preparation.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <span>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include <osg/BlendFunc>
#include <osg/Depth>
#include <osg/FrontFace>
#include <osg/PolygonMode>
#include <osg/Program>
#include <osg/StateSet>
#include <osg/Vec2d>

#include <components/debug/debuglog.hpp>
#include <components/diagnostics/scope.hpp>
#include <components/sceneutil/worldshadows.hpp>
#include <components/settings/shading.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/vulkan/breadcrumbs.hpp>
#include <components/vulkan/commands.hpp>
#include <components/vulkan/frame.hpp>

#include "../../gpuscenematerial.hpp"
#include "../../renderbin.hpp"
#include "framedriver.hpp"
#include "pipelinetable.hpp"

namespace MWRender
{
    namespace
    {
        using namespace GpuRecords;

        bool keepsFragmentDepth(std::span<const std::uint32_t> code)
        {
            bool replaces = false;
            const bool valid = Shader::visitInstructions(
                code, [&](std::uint32_t operation, std::span<const std::uint32_t> operands) {
                    // OpExecutionMode and OpExecutionModeId: DepthReplacing.
                    replaces = (operation == 16 || operation == 331) && operands.size() >= 2 && operands[1] == 12;
                    return !replaces;
                });
            return valid && !replaces;
        }

        /// fogvolume.glsl's farthest depth over its nearest.
        constexpr float sFogVolumeRatio = 8192.f / 64.f;

        /// gpuscene_cull.comp's flag for views without the prepass.
        constexpr std::uint32_t sViewSplitsFades = 2;

        static_assert(sizeof(CommandParams) <= Vulkan::sPushBlockBytes);

        static_assert(sizeof(ClusterBuildParams) <= Vulkan::sPushBlockBytes);

        static_assert(sizeof(LightCullParams) <= Vulkan::sPushBlockBytes);

        static_assert(sizeof(SlotMaskParams) <= Vulkan::sPushBlockBytes);

        /// Bytes the slot planes reserve.
        constexpr VkDeviceSize sSlotHead
            = VkDeviceSize{ Vulkan::Bindings::sShadowSlots } * SceneUtil::sSlotPlanes * sizeof(osg::Vec4f);

        /// The cull's counter at zero, then the negative lights.
        std::span<const std::uint32_t> counterWords(std::span<const SceneUtil::PointLight> lights, bool lit)
        {
            thread_local std::vector<std::uint32_t> words;
            words.assign(2, 0u);
            for (std::size_t index = 0; lit && index < lights.size(); ++index)
            {
                const osg::Vec4f& diffuse = lights[index].mDiffuse;
                // bindings.glsl's negativeLight: any channel below zero.
                if (diffuse.r() < 0.f || diffuse.g() < 0.f || diffuse.b() < 0.f)
                    words.push_back(static_cast<std::uint32_t>(index));
            }
            words[1] = static_cast<std::uint32_t>(words.size() - 2);
            return words;
        }

        /// A capsule the view matrix moved.
        SceneUtil::ActorCapsule viewCapsule(const SceneUtil::ActorCapsule& capsule, const osg::Matrixd& view)
        {
            const osg::Vec3d from = osg::Vec3d(capsule.mFrom.x(), capsule.mFrom.y(), capsule.mFrom.z()) * view;
            const osg::Vec3d to = osg::Vec3d(capsule.mTo.x(), capsule.mTo.y(), capsule.mTo.z()) * view;
            return { osg::Vec4f(osg::Vec3f(from), capsule.mFrom.w()), osg::Vec4f(osg::Vec3f(to), capsule.mTo.w()) };
        }

        static_assert(sizeof(SkinParams) <= Vulkan::sPushBlockBytes);

        static_assert(sizeof(ParticleParams) <= Vulkan::sPushBlockBytes);

        static_assert(sizeof(PoseParams) <= Vulkan::sPushBlockBytes);

        static_assert(sizeof(RaycastParams) <= Vulkan::sPushBlockBytes);

        // waterside.glsl reads the side alone.
        static_assert(offsetof(LayerParams, mSide) == 16);
        static_assert(offsetof(LayerParams, mBounds) == 24);
        static_assert(sizeof(LayerParams) <= Vulkan::sPushBlockBytes);

        constexpr VkShaderStageFlags sPushStages
            = VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;

        static_assert(sizeof(HeatParams) == Vulkan::sPushBlockBytes);

        /// The distortion target heat.frag writes.
        constexpr VkFormat sHeatFormat = VK_FORMAT_R8G8B8A8_UNORM;
        /// Hot boxes one view draws, nearest first.
        constexpr std::size_t sHeatBoxes = 32;
        /// heat.frag's fade end; farther boxes draw nothing.
        constexpr double sHeatReach = 4000.;
        /// heat.frag's noise repeats every this many units.
        constexpr double sHeatPeriod = 4096.;
        /// heat.frag's rise wraps after 256 cells at three a second.
        constexpr double sHeatCycle = 256. / 3.;
        /// Glowing patches one frame injects, nearest first.
        constexpr std::size_t sGlowRecords = 4096;
        /// The far voxel level's half extent.
        constexpr double sGlowReach = 48. * 128.;
        /// Boxes narrower than this get a stronger haze.
        constexpr double sHeatWide = 128.;
        /// The strongest boost a thin column gets.
        constexpr double sHeatBoost = 2.5;

        /// One set per water half; later composites share the last.
        constexpr std::uint32_t sLayerBlockSets = 2;

        /// Blocks of sixteen pixels a side, as layerpack.glsl.
        std::uint32_t layerBlocks(std::uint32_t width, std::uint32_t height)
        {
            return ((width + 15) / 16) * ((height + 15) / 16);
        }

        VkDeviceSize layerBlockBytes(std::uint32_t width, std::uint32_t height)
        {
            return VkDeviceSize{ layerBlocks(width, height) } * sLayerBlockSets * sizeof(std::uint32_t);
        }

        /// Slots per pixel within a thirty-second of the budget.
        /// Slots, nearest written depths, marks, shed sums, then block flags.
        VkDeviceSize layerBytes(std::uint32_t count, std::uint32_t width, std::uint32_t height)
        {
            const VkDeviceSize pixels = VkDeviceSize{ width } * height;
            return VkDeviceSize{ count } * pixels * sizeof(std::uint64_t) + pixels * 2 * sizeof(std::uint32_t)
                + pixels * 2 * sizeof(std::uint64_t) + layerBlockBytes(width, height);
        }

        std::uint32_t layerCount(VkDeviceSize budget, std::uint32_t width, std::uint32_t height, VkDeviceSize limit)
        {
            for (const std::uint32_t count : { 8u, 4u, 2u })
            {
                const VkDeviceSize bytes = layerBytes(count, width, height);
                if ((budget == 0 || bytes <= budget / 32) && (limit == 0 || bytes <= limit))
                    return count;
            }
            return 0;
        }

        constexpr std::size_t sMaxTaskGroups = 65535;

        // Room for every tagged view and eight untagged cameras.
        static_assert(sMaxGroupViews >= Clockwork::sOnDemandViewBase + 8);

        int binGroup(bool nested, int bin)
        {
            if (!nested)
            {
                if (bin < 0)
                    return 0;
                if (bin == 0)
                    return 2;
                return 4;
            }
            return bin < 0 ? 1 : 3;
        }

        /// The bin classic clears depth for.
        bool firstPersonBin(int bin, std::string_view name)
        {
            return bin == MWRender::RenderBin_FirstPerson && name == "DepthClear";
        }

        /// Views the timing rows carry separately.
        constexpr std::size_t sReportedViews = 4;

        constexpr std::array<const char*, sReportedViews> sViewVisible = {
            "view0_visible",
            "view1_visible",
            "view2_visible",
            "view3_visible",
        };

        constexpr std::array<const char*, sReportedViews> sViewCommands = {
            "view0_commands",
            "view1_commands",
            "view2_commands",
            "view3_commands",
        };

        constexpr std::array<const char*, sReportedViews> sViewDynamic = {
            "view0_dynamic",
            "view1_dynamic",
            "view2_dynamic",
            "view3_dynamic",
        };

        constexpr std::array<const char*, sReportedViews> sViewDynamicCommands = {
            "view0_dynamic_commands",
            "view1_dynamic_commands",
            "view2_dynamic_commands",
            "view3_dynamic_commands",
        };

        /// profile.glsl's ViewParams block.
        struct ViewBlock
        {
            float mModelView[16];
            float mProjection[16];
            float mModelViewProjection[16];
            float mModelViewInverse[16];
            float mNormal[12];
            float mClipPlane[4];
        };
        static_assert(sizeof(ViewBlock) == 320);

        /// scene.glsl's Scene block.
        struct SceneBlock
        {
            float mScreenRes[2];
            float mScreenPad[2];
            float mGridSize[3];
            float mNear;
            float mFar;
            float mNearPad[3];
            float mProjection[16];
            float mPlayerPos[3];
            float mWindSpeed;
            float mSkyBlendingStart;
            float mWaterHeight;
            std::uint32_t mWaterEnabled;
            std::uint32_t mWaterSurface;
            std::uint32_t mIsReflection;
            std::uint32_t mUseTreeAnim;
            float mTreePad[2];
            float mView[16];
            float mViewInverse[16];
            float mSimulationTime;
            float mDeltaFrameTime;
            std::uint32_t mTerrainPairReady;
            float mTerrainFadeTime;
            float mLodEye[3];
            std::uint32_t mLocationProfileFlags;
        };
        static_assert(sizeof(SceneBlock) == 320);
        static_assert(offsetof(SceneBlock, mLocationProfileFlags) == 316);
        static_assert(offsetof(SceneBlock, mLodEye) == 304);
        static_assert(offsetof(SceneBlock, mProjection) == 48);
        static_assert(offsetof(SceneBlock, mView) == 160);

        /// lib/light/sun.glsl's block.
        struct SunBlock
        {
            float mPosition[4];
            float mDiffuse[4];
            float mAmbient[4];
            float mSpecular[4];
            Clockwork::WeatherBlock mWeather;
        };
        static_assert(offsetof(SunBlock, mWeather) == 64);
        static_assert(offsetof(SunBlock, mWeather.mSkyColour) == 64 + 176);
        static_assert(offsetof(SunBlock, mWeather.mWater) == 64 + 208);
        static_assert(offsetof(SunBlock, mWeather.mMaterial) == 64 + 320);

        /// lib/light/shadowparams.glsl's block.
        constexpr std::size_t sShadowMatrices = 3;
        /// World units overlay movers sit past their pose.
        constexpr float sMoverPush = 8.f;

        struct ShadowBlock
        {
            float mShadowSpace[sShadowMatrices][16];
            float mValidRegion[sShadowMatrices][16];
            float mMaximumDistance;
            float mFadeStart;
            std::int32_t mLocalCount;
            float mLocalFloor;
            float mLocalReach[4];
            std::uint32_t mLocalBlockers;
            std::uint32_t mPeel;
            float mSunBlockerMargin;
            std::int32_t mWorldCount;
            std::int32_t mAlbedoCells[4];
            std::uint32_t mSunCasters;
            float mMoverPush;
            std::uint32_t mPadding[2];
            float mFarSpace[16];
            float mFarParams[4];
            float mFarPrevious[16];
        };
        static_assert(offsetof(ShadowBlock, mLocalReach) == 400);
        static_assert(offsetof(ShadowBlock, mPeel) == 420);
        static_assert(offsetof(ShadowBlock, mSunBlockerMargin) == 424);
        static_assert(offsetof(ShadowBlock, mWorldCount) == 428);
        // An ivec4 aligns to 16, count or not.
        static_assert(offsetof(ShadowBlock, mAlbedoCells) == 432);
        static_assert(offsetof(ShadowBlock, mSunCasters) == 448);
        static_assert(offsetof(ShadowBlock, mMoverPush) == 452);
        static_assert(offsetof(ShadowBlock, mFarSpace) == 464);
        static_assert(offsetof(ShadowBlock, mFarParams) == 528);
        static_assert(offsetof(ShadowBlock, mFarPrevious) == 544);
        static_assert(sShadowMatrices >= Vulkan::Bindings::sShadowCascades);

        /// compatibility/fog.glsl's block.
        struct FogBlock
        {
            float mColor[4];
            float mUnderwaterColor[4];
            float mAerial[4];
            float mStart;
            float mUnderwaterStart;
            float mEnd;
            float mUnderwaterEnd;
            float mDepth;
            float mVisibility;
            float mPadding[2];
            float mGloom[4];
            float mDrift[3][4];
            float mWind[4];
            float mSun[4];
        };
        static_assert(offsetof(FogBlock, mVisibility) == 68);
        static_assert(offsetof(FogBlock, mGloom) == 80);
        static_assert(offsetof(FogBlock, mDrift) == 96);
        static_assert(offsetof(FogBlock, mSun) == 160);

        /// A block member a view camera may override.
        struct ViewMember
        {
            std::string_view mName;
            VkDeviceSize mOffset;
            std::uint32_t mBytes;
        };

        /// A bucket that keeps its fill in wireframe.
        bool fills(const osg::StateSet& state)
        {
            const auto* mode
                = dynamic_cast<const osg::PolygonMode*>(state.getAttribute(osg::StateAttribute::POLYGONMODE));
            return mode != nullptr && mode->getMode(osg::PolygonMode::FRONT) == osg::PolygonMode::FILL;
        }

        void writeVector(float (&target)[4], const osg::Vec4f& vector)
        {
            for (int index = 0; index < 4; ++index)
                target[index] = vector[index];
        }

        void writeMatrix(float (&target)[16], const osg::Matrixd& matrix)
        {
            for (int index = 0; index < 16; ++index)
                target[index] = static_cast<float>(matrix.ptr()[index]);
        }

        bool modeOn(const osg::StateSet& state, osg::StateAttribute::GLMode mode, bool fallback)
        {
            const osg::StateAttribute::GLModeValue value = state.getMode(mode);
            if (value == osg::StateAttribute::INHERIT)
                return fallback;
            return (value & osg::StateAttribute::ON) != 0;
        }

        /// The state ShadowsBin would give this bucket.
        GpuScene::CastingState castingState(const osg::StateSet& state)
        {
            GpuScene::CastingState result;
            const auto* const alpha
                = dynamic_cast<const osg::AlphaFunc*>(state.getAttribute(osg::StateAttribute::ALPHAFUNC));
            if (alpha != nullptr)
                result.mFunction = static_cast<int>(alpha->getFunction());
            result.mBlend = modeOn(state, GL_BLEND, false);
            result.mCullFace = modeOn(state, GL_CULL_FACE, true);
            return result;
        }

        /// Only blended casters test alpha.
        std::size_t castingRecord(const GpuScene::CastingState& casting)
        {
            const bool diffuse = casting.mBlend || casting.mFunction != GL_ALWAYS;
            return (diffuse ? 2u : 0u) | (casting.mBlend ? 1u : 0u);
        }

        /// The two members ShadowsBin sets per graph.
        void writeCasting(
            const Clockwork::BlockLayout& blocks, const GpuScene::CastingState& casting, std::span<std::byte> record)
        {
            const std::uint32_t diffuse = casting.mBlend || casting.mFunction != GL_ALWAYS ? 1u : 0u;
            const std::uint32_t alphaTest = casting.mBlend ? 1u : 0u;
            for (const Clockwork::BlockMember& member : blocks)
            {
                const std::uint32_t* value = nullptr;
                if (member.mName == "useDiffuseMapForShadowAlpha")
                    value = &diffuse;
                else if (member.mName == "alphaTestShadows")
                    value = &alphaTest;
                if (value == nullptr || member.mBytes != sizeof(std::uint32_t)
                    || member.mOffset + member.mBytes > record.size())
                    continue;
                std::memcpy(record.data() + member.mOffset, value, sizeof(std::uint32_t));
            }
        }

        static_assert(sMaxPlanes <= 32);

        /// Planes some item may fail; empty when every item fails.
        std::optional<std::uint32_t> crossedPlanes(
            std::span<const osg::Vec4f> planes, const osg::Vec3f& center, float radius)
        {
            assert(planes.size() <= 32);
            if (!(radius >= 0.f))
                return static_cast<std::uint32_t>((std::uint64_t{ 1 } << planes.size()) - 1);
            // Covers the widest item margin and the radius rounding.
            const float centerMargin = 1e-4f * (center.length() + radius) + 1e-2f;
            const float reach = radius * (1.f + 1e-4f) + 1e-2f;
            std::uint32_t crossed = 0;
            for (std::size_t index = 0; index < planes.size(); ++index)
            {
                const osg::Vec4f& plane = planes[index];
                // Item tests read distances in unit planes.
                if (std::abs(osg::Vec3f(plane.x(), plane.y(), plane.z()).length2() - 1.f) > 1e-3f)
                {
                    crossed |= std::uint32_t{ 1 } << index;
                    continue;
                }
                const float margin = centerMargin + 1e-4f * std::abs(plane.w());
                const float distance
                    = plane.x() * center.x() + plane.y() * center.y() + plane.z() * center.z() + plane.w();
                if (distance < -reach - margin)
                    return std::nullopt;
                if (distance < reach)
                    crossed |= std::uint32_t{ 1 } << index;
            }
            return crossed;
        }

        /// Tests the sphere against the planes the mask names.
        bool intersectsPlanes(
            std::span<const osg::Vec4f> planes, std::uint32_t mask, const osg::Vec3f& center, float radius)
        {
            // Margin covers CPU and GPU rounding differences.
            const float centerMargin = 1e-4f * center.length() + 1e-2f;
            for (; mask != 0; mask &= mask - 1)
            {
                const osg::Vec4f& plane = planes[static_cast<std::size_t>(std::countr_zero(mask))];
                const float margin = centerMargin + 1e-4f * std::abs(plane.w());
                const float distance
                    = plane.x() * center.x() + plane.y() * center.y() + plane.z() * center.z() + plane.w();
                if (distance < -radius - margin)
                    return false;
            }
            return true;
        }
    }

    void GpuScene::failUploads(PendingWork& work, bool meshes)
    {
        Vk& vk = *mVk;
        const VkDeviceSize vertexCap = vk.mVertex.mCapacity;
        std::lock_guard<std::mutex> lock(mMutex);
        if (!std::exchange(mGrowthWarned, true))
            Log(Debug::Warning) << "GPU buffer growth failed; some objects are not drawn.";
        if (meshes)
        {
            mMeshCapBytes.store(vertexCap, std::memory_order_relaxed);
            mMeshCapInputs = { mTextures->mBudgetBytes, mTextures->mReservedBytes.load(std::memory_order_relaxed) };
        }
        std::erase_if(work.mMeshes, [&](PendingMesh& mesh) {
            const bool fits = mesh.mVertexOffset * sizeof(GpuVertex) + mesh.mVertices.size() <= vertexCap
                && (mesh.mSourceOffset == sInvalid
                    || mesh.mSourceOffset * sizeof(GpuVertex) + mesh.mVertices.size() <= vk.mSkinSource.mCapacity)
                && (mesh.mIndexOffset + mesh.mIndices.size()) * sizeof(std::uint32_t) <= vk.mIndex.mCapacity;
            if (fits)
                return false;
            // Another mesh may hold the range.
            if (mesh.mMesh < mMeshes.size() && mMeshes[mesh.mMesh].mKey != nullptr
                && static_cast<std::uint32_t>(mMeshes[mesh.mMesh].mBaseVertex) == mesh.mVertexOffset)
            {
                mMeshes[mesh.mMesh].mFailed = true;
                // Rebuild drops the failed batch.
                mBatchesDirty = true;
                mesh.mRetry = true;
                mFailedMeshes.push_back(std::move(mesh));
            }
            return true;
        });
        std::erase_if(work.mInstances, [&](const PendingInstances& pending) {
            const bool fits = (pending.mFirst + pending.mRecords.size()) * sizeof(GpuInstance) <= vk.mInstance.mCapacity
                && (pending.mFirst + pending.mOcclusion.size()) * sizeof(GpuOcclusion) <= vk.mOcclusion.mCapacity;
            if (fits)
                return false;
            dropChunkDrawsLocked(pending.mChunk, pending.mGeneration);
            return true;
        });
        std::erase_if(work.mSkins, [&](const PendingSkin& skin) {
            const bool fits = (skin.mFirst + skin.mGroups.size()) * sizeof(std::uint32_t) <= vk.mSkinGroup.mCapacity
                && (skin.mGroupFirst + skin.mGroupRanges.size()) * sizeof(GpuSkinGroup) <= vk.mSkinRange.mCapacity
                && (skin.mInfluenceFirst + skin.mInfluences.size()) * sizeof(GpuSkinInfluence)
                    <= vk.mSkinInfluence.mCapacity;
            const auto registered = mSkinMeshes.find(skin.mMesh);
            // A dropped registration frees these ranges.
            const bool live = registered != mSkinMeshes.end() && registered->second.mGroupFirst == skin.mGroupFirst
                && registered->second.mInfluenceFirst == skin.mInfluenceFirst;
            if (fits && live)
                return false;
            if (live)
                dropSkinLocked(skin.mMesh);
            return true;
        });
        std::erase_if(work.mRigs, [&](const PendingRig& rig) {
            const bool fits = (rig.mRecord + 1) * sizeof(GpuRigRecord) <= vk.mRigRecord.mCapacity
                && (rig.mBones.empty()
                    || (rig.mBoneFirst + rig.mBones.size()) * sizeof(GpuBoneRecord) <= vk.mRigBone.mCapacity);
            const auto registered = mSkinMeshes.find(rig.mMesh);
            const bool live = registered != mSkinMeshes.end() && registered->second.mRecord == rig.mRecord;
            if (fits && live)
                return false;
            if (live)
                dropSkinLocked(rig.mMesh);
            return true;
        });
        std::erase_if(work.mTopologies, [&](const PendingTopology& pending) {
            ActorTopology& topology = *pending.mTopology;
            const std::size_t words = std::max<std::size_t>(topology.mWords.size(), 1);
            if (topology.mFirst == sInvalid)
                return true;
            if ((topology.mFirst + words) * sizeof(std::uint32_t) <= vk.mActorTopology.mCapacity)
                return false;
            mTopologyWords.free(topology.mFirst, static_cast<std::uint32_t>(words));
            topology.mFirst = sInvalid;
            return true;
        });
        std::erase_if(work.mMaterials, [&](const PendingMaterial& material) {
            if ((material.mIndex + 1) * sizeof(GpuMaterial) <= vk.mMaterial.mCapacity)
                return false;
            if (material.mIndex < mMaterialStates.size()
                && mMaterialStates[material.mIndex] != MaterialState::Published)
                publishMaterialLocked(material.mIndex);
            return true;
        });
    }

    bool GpuScene::upload(PendingWork& work)
    {
        CLOCKWORK_SCOPE("clockwork.scene.upload");
        Vk& vk = *mVk;
        vk.mCompositeSkipped = 0;

        std::size_t vertexBytes = 0;
        std::size_t skinSourceBytes = 0;
        std::size_t indexBytes = 0;
        for (const PendingMesh& mesh : work.mMeshes)
        {
            vertexBytes = std::max(vertexBytes, mesh.mVertexOffset * sizeof(GpuVertex) + mesh.mVertices.size());
            // Only skinned meshes read the source arena.
            if (mesh.mSourceOffset != sInvalid)
                skinSourceBytes
                    = std::max(skinSourceBytes, mesh.mSourceOffset * sizeof(GpuVertex) + mesh.mVertices.size());
            indexBytes = std::max(indexBytes, (mesh.mIndexOffset + mesh.mIndices.size()) * sizeof(std::uint32_t));
        }
        std::size_t instanceBytes = static_cast<std::size_t>(work.mInstanceExtent) * sizeof(GpuInstance);
        std::size_t occlusionBytes = static_cast<std::size_t>(work.mInstanceExtent) * sizeof(GpuOcclusion);
        std::size_t chunkSpan = 0;
        for (const PendingInstances& pending : work.mInstances)
        {
            instanceBytes = std::max(instanceBytes, (pending.mFirst + pending.mRecords.size()) * sizeof(GpuInstance));
            occlusionBytes
                = std::max(occlusionBytes, (pending.mFirst + pending.mOcclusion.size()) * sizeof(GpuOcclusion));
            chunkSpan = std::max(chunkSpan, static_cast<std::size_t>(pending.mChunk) + 1);
        }
        std::size_t materialBytes = 0;
        for (const PendingMaterial& material : work.mMaterials)
            materialBytes = std::max(materialBytes, (material.mIndex + 1) * sizeof(GpuMaterial));
        std::size_t skinGroupBytes = 0;
        std::size_t skinRangeBytes = 0;
        std::size_t skinInfluenceBytes = 0;
        for (const PendingSkin& skin : work.mSkins)
        {
            skinGroupBytes = std::max(skinGroupBytes, (skin.mFirst + skin.mGroups.size()) * sizeof(std::uint32_t));
            skinRangeBytes
                = std::max(skinRangeBytes, (skin.mGroupFirst + skin.mGroupRanges.size()) * sizeof(GpuSkinGroup));
            skinInfluenceBytes = std::max(
                skinInfluenceBytes, (skin.mInfluenceFirst + skin.mInfluences.size()) * sizeof(GpuSkinInfluence));
        }
        std::size_t rigRecordBytes = 0;
        std::size_t rigBoneBytes = 0;
        for (const PendingRig& rig : work.mRigs)
        {
            rigRecordBytes = std::max(rigRecordBytes, (rig.mRecord + 1) * sizeof(GpuRigRecord));
            if (!rig.mBones.empty())
                rigBoneBytes = std::max(rigBoneBytes, (rig.mBoneFirst + rig.mBones.size()) * sizeof(GpuBoneRecord));
        }
        std::size_t topologyBytes = 0;
        for (const PendingTopology& pending : work.mTopologies)
            if (pending.mTopology->mFirst != sInvalid)
                topologyBytes = std::max(topologyBytes,
                    (pending.mTopology->mFirst + std::max<std::size_t>(pending.mTopology->mWords.size(), 1))
                        * sizeof(std::uint32_t));
        if (!work.mInstances.empty())
            vk.uploadBarrier();
        // Twice the eviction target in vertices, as the pool counts.
        const std::size_t meshLimit = mTextures->mBudgetBytes == 0
            ? 0
            : (mTextures->mBudgetBytes / 4 / SceneUtil::sBudgetVertexBytes
                  + mWideRecords.load(std::memory_order_relaxed))
                * sizeof(GpuVertex);
        bool meshes = vk.grow(vk.mVertex, vertexBytes, meshLimit);
        meshes = vk.grow(vk.mSkinSource, skinSourceBytes, meshLimit) && meshes;
        meshes = vk.grow(vk.mIndex, indexBytes) && meshes;
        bool grown = vk.grow(vk.mSkinGroup, skinGroupBytes) && meshes;
        grown = vk.grow(vk.mSkinRange, skinRangeBytes) && grown;
        grown = vk.grow(vk.mSkinInfluence, skinInfluenceBytes) && grown;
        grown = vk.grow(vk.mRigRecord, rigRecordBytes) && grown;
        grown = vk.grow(vk.mRigBone, rigBoneBytes) && grown;
        grown = vk.grow(vk.mActorTopology, topologyBytes) && grown;
        grown = vk.grow(vk.mMaterial, materialBytes) && grown;
        const VkDeviceSize oldInstanceCapacity = vk.mInstance.mCapacity;
        const VkDeviceSize oldOcclusionCapacity = vk.mOcclusion.mCapacity;
        grown = vk.grow(vk.mInstance, instanceBytes) && grown;
        grown = vk.grow(vk.mOcclusion, occlusionBytes) && grown;
        mTextures->mReservedBytes.store(vk.reservedBytes(), std::memory_order_relaxed);
        if (!grown)
            failUploads(work, !meshes);
        // A retried mesh that fits draws from the next frame.
        if (std::any_of(work.mMeshes.begin(), work.mMeshes.end(), [](const PendingMesh& mesh) { return mesh.mRetry; }))
        {
            std::lock_guard<std::mutex> lock(mMutex);
            for (const PendingMesh& mesh : work.mMeshes)
                if (mesh.mRetry && mesh.mMesh < mMeshes.size() && mMeshes[mesh.mMesh].mKey != nullptr
                    && static_cast<std::uint32_t>(mMeshes[mesh.mMesh].mBaseVertex) == mesh.mVertexOffset)
                    mMeshes[mesh.mMesh].mFailed = false;
            mBatchesDirty = true;
        }

        const std::uint64_t instanceCapacity = vk.mInstance.mCapacity / sizeof(GpuInstance);
        const std::uint64_t occlusionCapacity = vk.mOcclusion.mCapacity / sizeof(GpuOcclusion);
        work.mInstanceExtent = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(work.mInstanceExtent, std::min(instanceCapacity, occlusionCapacity)));
        const bool instanceGrown = vk.mInstance.mCapacity > oldInstanceCapacity;
        const bool occlusionGrown = vk.mOcclusion.mCapacity > oldOcclusionCapacity;
        if (instanceGrown)
            vk.zero(vk.mInstance, oldInstanceCapacity, vk.mInstance.mCapacity - oldInstanceCapacity);
        if (occlusionGrown)
            vk.zero(vk.mOcclusion, oldOcclusionCapacity, vk.mOcclusion.mCapacity - oldOcclusionCapacity);
        if (instanceGrown || occlusionGrown)
            vk.barrier();

        const std::size_t materialCount = static_cast<std::size_t>(
            std::min<VkDeviceSize>(materialBytes, vk.mMaterial.mCapacity) / sizeof(GpuMaterial));
        if (vk.mMaterialPendingLast.size() < materialCount)
            vk.mMaterialPendingLast.resize(materialCount);
        for (std::size_t i = 0; i < work.mMaterials.size(); ++i)
            vk.mMaterialPendingLast[work.mMaterials[i].mIndex] = i;
        // Unordered copies to one record race; the newest one wins.
        if (vk.mRigPendingLast.size() < rigRecordBytes / sizeof(GpuRigRecord))
            vk.mRigPendingLast.resize(rigRecordBytes / sizeof(GpuRigRecord));
        for (std::size_t i = 0; i < work.mRigs.size(); ++i)
            vk.mRigPendingLast[work.mRigs[i].mRecord] = i;

        for (const PendingMesh& mesh : work.mMeshes)
        {
            vk.upload(vk.mVertex, mesh.mVertexOffset * sizeof(GpuVertex), mesh.mVertices.data(), mesh.mVertices.size());
            if (mesh.mSourceOffset != sInvalid)
                vk.upload(vk.mSkinSource, mesh.mSourceOffset * sizeof(GpuVertex), mesh.mVertices.data(),
                    mesh.mVertices.size());
            if (!mesh.mIndices.empty())
                vk.upload(vk.mIndex, mesh.mIndexOffset * sizeof(std::uint32_t), mesh.mIndices.data(),
                    mesh.mIndices.size() * sizeof(std::uint32_t));
        }
        // Copies to one chunk keep their queue order.
        thread_local std::vector<std::uint32_t> waves;
        waves.assign(chunkSpan, 0);
        std::uint32_t wave = 1;
        for (const PendingInstances& pending : work.mInstances)
        {
            if (waves[pending.mChunk] == wave)
            {
                vk.barrier();
                ++wave;
            }
            waves[pending.mChunk] = wave;
            vk.upload(vk.mInstance, pending.mFirst * sizeof(GpuInstance), pending.mRecords.data(),
                pending.mRecords.size() * sizeof(GpuInstance));
            vk.upload(vk.mOcclusion, pending.mFirst * sizeof(GpuOcclusion), pending.mOcclusion.data(),
                pending.mOcclusion.size() * sizeof(GpuOcclusion));
        }
        for (const PendingSkin& skin : work.mSkins)
        {
            vk.upload(vk.mSkinGroup, skin.mFirst * sizeof(std::uint32_t), skin.mGroups.data(),
                skin.mGroups.size() * sizeof(std::uint32_t));
            vk.upload(vk.mSkinRange, skin.mGroupFirst * sizeof(GpuSkinGroup), skin.mGroupRanges.data(),
                skin.mGroupRanges.size() * sizeof(GpuSkinGroup));
            vk.upload(vk.mSkinInfluence, skin.mInfluenceFirst * sizeof(GpuSkinInfluence), skin.mInfluences.data(),
                skin.mInfluences.size() * sizeof(GpuSkinInfluence));
        }
        for (std::size_t i = 0; i < work.mRigs.size(); ++i)
        {
            const PendingRig& rig = work.mRigs[i];
            if (vk.mRigPendingLast[rig.mRecord] == i)
                vk.upload(vk.mRigRecord, rig.mRecord * sizeof(GpuRigRecord), &rig.mData, sizeof(GpuRigRecord));
            vk.upload(vk.mRigBone, VkDeviceSize{ rig.mBoneFirst } * sizeof(GpuBoneRecord), rig.mBones.data(),
                rig.mBones.size() * sizeof(GpuBoneRecord));
        }
        for (const PendingTopology& pending : work.mTopologies)
            if (pending.mTopology->mFirst != sInvalid)
                vk.upload(vk.mActorTopology, VkDeviceSize{ pending.mTopology->mFirst } * sizeof(std::uint32_t),
                    pending.mTopology->mWords.data(), pending.mTopology->mWords.size() * sizeof(std::uint32_t));
        for (std::size_t i = 0; i < work.mMaterials.size(); ++i)
        {
            PendingMaterial& material = work.mMaterials[i];
            if (vk.mMaterialPendingLast[material.mIndex] != i)
                continue;
            vk.setMaterial(material);
            vk.upload(vk.mMaterial, material.mIndex * sizeof(GpuMaterial), &material.mRecord, sizeof(GpuMaterial));
        }
        vk.renderComposites(*this);
        for (PendingRetire& retired : work.mRetired)
            vk.retireMaterial(std::move(retired));
        mTextureHandles.store(vk.mSlots.size(), std::memory_order_relaxed);
        if (work.mBatchesRebuilt)
        {
            const std::vector<GpuBatch>& batches = work.mBatches;
            const std::size_t batchBytes = std::max<std::size_t>(batches.size(), 1) * sizeof(GpuBatch);
            if (!vk.grow(vk.mBatch, batchBytes))
            {
                Log(Debug::Warning) << "GPU batch buffer allocation failed.";
                // The next frame rebuilds and tries again.
                std::lock_guard<std::mutex> lock(mMutex);
                mBatchesDirty = true;
                return false;
            }
            if (!batches.empty())
                vk.upload(vk.mBatch, 0, batches.data(), batches.size() * sizeof(GpuBatch));
            vk.mBatchCount = static_cast<std::uint32_t>(batches.size());
            vk.mSlotCount = work.mSlotCount;
            vk.mCommandCount = work.mCommandCount;
            const std::vector<std::array<std::uint32_t, 2>>& spans = work.mBucketSpans;
            vk.mBucketCount = 0;
            if (!spans.empty() && vk.grow(vk.mBucketSpan, spans.size() * sizeof(spans[0])))
            {
                vk.upload(vk.mBucketSpan, 0, spans.data(), spans.size() * sizeof(spans[0]));
                vk.mBucketCount = static_cast<std::uint32_t>(spans.size());
            }
            vk.mDepthBucketCount = 0;
            vk.mDepthBatchCount = 0;
            vk.mDepthCommandCount = 0;
            const auto& depthSpans = work.mDepthSpans;
            const auto& depthBatches = work.mDepthBatches;
            if (!depthSpans.empty() && !depthBatches.empty()
                && vk.grow(vk.mDepthSpan, depthSpans.size() * sizeof(depthSpans[0]))
                && vk.grow(vk.mDepthBatch, depthBatches.size() * sizeof(depthBatches[0])))
            {
                vk.upload(vk.mDepthSpan, 0, depthSpans.data(), depthSpans.size() * sizeof(depthSpans[0]));
                vk.upload(vk.mDepthBatch, 0, depthBatches.data(), depthBatches.size() * sizeof(depthBatches[0]));
                vk.mDepthBucketCount = static_cast<std::uint32_t>(depthSpans.size());
                vk.mDepthBatchCount = static_cast<std::uint32_t>(depthBatches.size());
                vk.mDepthCommandCount = work.mDepthCommandCount;
            }
            vk.mViewCapacity = 0;
        }
        return true;
    }

    GpuScene::Vk::CullParams GpuScene::Vk::cullParams(
        CullPass pass, std::uint32_t instances, std::uint32_t chunks, std::uint32_t views, std::uint32_t ordered) const
    {
        CullParams cull{};
        cull.mOccluderPixelSize = sOccluderPixelSize;
        cull.mCullPass = static_cast<std::uint32_t>(pass);
        cull.mInstanceCount = instances;
        cull.mChunkCount = chunks;
        cull.mViewCount = views;
        cull.mSlotCount = mSlotCount;
        cull.mBatchCount = mBatchCount;
        cull.mPyramidLevels = static_cast<std::int32_t>(mPyramid.mLevels);
        cull.mVisibilityOffset = mVisibilityOffset;
        cull.mOrderedCount = ordered;
        cull.mOcclusionOffset = mOcclusionOffset;
        cull.mCaptureOffset = mCaptureOffset;
        cull.mFadeCountOffset = mFadeCountOffset;
        return cull;
    }

    CommandParams GpuScene::Vk::commandParams(
        std::uint32_t views, std::uint32_t instances, std::uint32_t ordered, std::int32_t splitPass) const
    {
        CommandParams commands{};
        commands.mViewCount = views;
        commands.mSlotCount = mSlotCount;
        commands.mBatchCount = mBatchCount;
        commands.mCommandCount = mCommandCount;
        commands.mInstanceCount = instances;
        commands.mVisibilityOffset = mVisibilityOffset;
        commands.mOrderedVisible = mOrderedVisible;
        commands.mOrderedCommand = mOrderedCommand;
        commands.mOrderedCount = ordered;
        commands.mSplitCommand = mSplitCommand;
        commands.mSplitView = mSeed.mView;
        commands.mSplitPass = splitPass;
        commands.mGateCommand = mGateCommand;
        commands.mBucketCount = mBucketCount;
        commands.mFadeCountOffset = mFadeCountOffset;
        commands.mFadeCommand = mFadeCommand;
        commands.mFadeGate = mFadeGate;
        return commands;
    }

    bool GpuScene::dispatch(const std::vector<GpuView>& views, std::uint32_t instanceExtent,
        const std::vector<GpuPlacement>& placementData, std::uint32_t ordered, CullPass pass)
    {
        Vk& vk = *mVk;
        if (vk.mVertex.mBuffer == VK_NULL_HANDLE || views.empty())
            return true;
        vk.stream(
            vk.mPlacements[vk.mPlacementIndex], placementData.data(), placementData.size() * sizeof(GpuPlacement));
        vk.stream(vk.mView, views.data(), views.size() * sizeof(GpuView));
        const VkDeviceSize countWords = VkDeviceSize{ vk.mOcclusionOffset } + Vk::sOcclusionWords;
        vk.zero(vk.mCount, 0, countWords * sizeof(std::uint32_t));
        vk.cullBarrier();
        // Live commands raise these draw counts again.
        vk.zero(vk.mCommand, VkDeviceSize{ vk.mGateCommand } * sizeof(GpuCommand),
            (views.size() + 1) * vk.mBucketCount * sizeof(GpuCommand));
        if (vk.mSplitViews != 0)
            vk.zero(vk.mCommand, VkDeviceSize{ vk.mFadeGate } * sizeof(GpuCommand),
                views.size() * vk.mBucketCount * sizeof(GpuCommand));
        if (vk.mSlabView < views.size() && vk.mDepthBucketCount != 0)
            vk.zero(vk.mCommand, VkDeviceSize{ vk.mSlabGate } * sizeof(GpuCommand),
                VkDeviceSize{ sSlabs } * vk.mDepthBucketCount * sizeof(GpuCommand));
        vk.bindFrame();
        if (vk.mBatchCount == 0)
            return true;
        vk.bindPass();

        const Vk::CullParams cull
            = vk.cullParams(pass, instanceExtent, static_cast<std::uint32_t>(placementData.size() / views.size()),
                static_cast<std::uint32_t>(views.size()), ordered);
        const std::uint32_t cullGroups = (instanceExtent + sWorkGroupSize - 1) / sWorkGroupSize;

        vk.mDevice.mRing->beginTimestamp("gpu.cull");
        vk.dispatch(Vk::StageCull, &cull, sizeof(cull), cullGroups, 1);
        vk.mDevice.mRing->endTimestamp();
        vk.barrier();
        if (vk.mTablesFrame)
        {
            vk.mCullStaged.mViews = views;
            vk.mCullStaged.mPlacements = placementData;
        }
        // A trace alone reasons for the main view.
        Vk::CullParams reasons = cull;
        reasons.mViewCount = vk.mTablesFrame ? cull.mViewCount : 1;
        // A seeded frame reasons after its resolve.
        const bool reasoned = pass != CullPass::Seed
            && vk.cullReasons(&reasons, sizeof(reasons), instanceExtent, cullGroups, reasons.mViewCount);

        const CommandParams commands
            = vk.commandParams(cull.mViewCount, instanceExtent, ordered, pass == CullPass::Seed ? 1 : 0);

        vk.mDevice.mRing->beginTimestamp("gpu.commands");
        vk.dispatch(Vk::StageCommands, &commands, sizeof(commands),
            (std::max(vk.mBatchCount, ordered) + sWorkGroupSize - 1) / sWorkGroupSize, cull.mViewCount);
        // The slab sort reads only the cull, beside the commands.
        vk.sortSlabs(cull.mChunkCount);
        // The seed prepass draws whole spans; the resolve packs.
        if (pass == CullPass::Seed)
        {
            vk.mPackCurrent = false;
            // Views without slabs skip this barrier.
            if (vk.mSlabsSorted)
            {
                vk.barrier();
                vk.packSlabs();
            }
        }
        else
            vk.packCommands(cull.mViewCount);
        vk.mDevice.mRing->endTimestamp();
        vk.barrier();
        if (reasoned)
            vk.copyReasons(instanceExtent, cull.mViewCount);
        vk.mDispatched = cull.mViewCount;
        vk.mTested = instanceExtent;
        vk.mSeed.mInstances = instanceExtent;
        vk.mSeed.mChunks = cull.mChunkCount;
        vk.mSeed.mViews = cull.mViewCount;
        vk.mSeed.mOrdered = ordered;
        vk.mSeed.mSeeded = pass == CullPass::Seed;
        return true;
    }

    bool GpuScene::occlusionSeeded() const
    {
        return mVk != nullptr && mVk->mSeed.mSeeded;
    }

    std::optional<GpuScene::OcclusionCounts> GpuScene::takeOcclusionCounts()
    {
        return mVk != nullptr ? std::exchange(mVk->mMainCounts, std::nullopt) : std::nullopt;
    }

    void GpuScene::resolveOcclusion(bool ready)
    {
        Vk& vk = *mVk;
        if (!ready)
            vk.clearPyramid();
        if (!vk.mSeed.mSeeded || vk.mVertex.mBuffer == VK_NULL_HANDLE || vk.mBatchCount == 0)
            return;
        vk.resolveBarrier();
        if (vk.mComputeSet != VK_NULL_HANDLE)
            vkCmdBindDescriptorSets(vk.mDevice.mRing->commands(), VK_PIPELINE_BIND_POINT_COMPUTE,
                vk.mDevice.mLayouts->pipeline(), 0, 1, &vk.mComputeSet, 0, nullptr);
        vk.bindPass();

        Vk::CullParams cull = vk.cullParams(
            CullPass::Resolve, vk.mSeed.mInstances, vk.mSeed.mChunks, vk.mSeed.mViews, vk.mSeed.mOrdered);
        cull.mOcclusionReady = ready ? 1 : 0;
        const std::uint32_t cullGroups = (cull.mInstanceCount + sWorkGroupSize - 1) / sWorkGroupSize;

        vk.mDevice.mRing->beginTimestamp("gpu.cull.resolve");
        vk.dispatch(Vk::StageCull, &cull, sizeof(cull), cullGroups, 1);
        vk.mDevice.mRing->endTimestamp();
        vk.barrier();
        Vk::CullParams reasons = cull;
        reasons.mViewCount = vk.mTablesFrame ? cull.mViewCount : 1;
        const bool reasoned
            = vk.cullReasons(&reasons, sizeof(reasons), cull.mInstanceCount, cullGroups, reasons.mViewCount);

        CommandParams commands = vk.commandParams(cull.mViewCount, cull.mInstanceCount, cull.mOrderedCount, 2);
        commands.mSeedCommand = vk.mSeedCommand;

        vk.mDevice.mRing->beginTimestamp("gpu.commands");
        vk.dispatch(Vk::StageCommands, &commands, sizeof(commands),
            (std::max(vk.mBatchCount, cull.mOrderedCount) + sWorkGroupSize - 1) / sWorkGroupSize, cull.mViewCount);
        vk.packCommands(cull.mViewCount);
        vk.mDevice.mRing->endTimestamp();
        vk.barrier();
        if (reasoned)
            vk.copyReasons(cull.mInstanceCount, cull.mViewCount);
        vk.copyCounts(vk.mDispatched);
        // The rest prepass fetches the resolved slots.
        vk.drawBarrier();
    }

    std::uint32_t GpuScene::Vk::firstCapped(const ClusterState& cluster)
    {
        const osg::Vec3i& grid = cluster.mGrid;
        if (cluster.mLights.empty())
            return static_cast<std::uint32_t>(grid.x() * grid.y() * grid.z());
        double fovy = 0;
        double aspect = 0;
        double near = 0;
        double far = 0;
        cluster.mProjection.getPerspective(fovy, aspect, near, far);
        // Matches cluster.comp's slice planes.
        int slice = 0;
        while (slice < grid.z()
            && near * std::pow(cluster.mFar / near, static_cast<double>(slice) / grid.z()) < cluster.mCapDepth)
            ++slice;
        return static_cast<std::uint32_t>(slice * grid.x() * grid.y());
    }

    void GpuScene::Vk::markWorldLayers(const ViewRecord& record, std::size_t buckets)
    {
        const ClusterState& cluster = record.mCluster;
        // Without masks the test keeps every bucket.
        if (cluster.mMasks.size() <= cluster.mLightIds.size())
        {
            mLayerWorld.assign(buckets, 1);
            return;
        }
        mLayerWorld.assign(buckets, 0);
        const std::size_t head = cluster.mMasks.size() - cluster.mLightIds.size();
        thread_local std::vector<osg::Vec4f> spheres;
        spheres.clear();
        for (std::size_t index = 0; index < cluster.mLights.size(); ++index)
        {
            // A light past the masks may hold any record.
            if (index < cluster.mLightIds.size()
                && ((cluster.mMasks[head + index] >> Vulkan::Bindings::sShadowSlots) & 0x3fu) == 0)
                continue;
            const SceneUtil::PointLight& light = cluster.mLights[index];
            const osg::Vec3d view(light.mPosition.x(), light.mPosition.y(), light.mPosition.z());
            spheres.emplace_back(osg::Vec3f(view * cluster.mViewInverse - record.mOrigin), light.mRadius);
        }
        if (spheres.empty())
            return;
        // Float positions round; one unit covers them.
        const auto meets = [&](const osg::Vec3f& centre, float radius) {
            return std::any_of(spheres.begin(), spheres.end(), [&](const osg::Vec4f& sphere) {
                const float reach = radius + sphere.w() + 1.f;
                return (centre - osg::Vec3f(sphere.x(), sphere.y(), sphere.z())).length2() <= reach * reach;
            });
        };
        std::size_t offset = 0;
        for (const ViewRecord::ChunkRef& reference : record.mChunks)
        {
            const std::size_t count = std::min<std::size_t>(reference.mOrderedCount, record.mOrdered.size() - offset);
            const std::size_t first = offset;
            offset += count;
            if (reference.mRadius >= 0.f && !meets(reference.mOffset, reference.mRadius))
                continue;
            for (const OrderedStatic& item : std::span(record.mOrdered).subspan(first, count))
                if (item.mBucket < buckets && mLayerWorld[item.mBucket] == 0 && layers(item.mBucket)
                    && meets(item.mCenter + reference.mOffset, item.mRadius))
                    mLayerWorld[item.mBucket] = 1;
        }
    }

    std::uint32_t GpuScene::Vk::fadedCopies(const ClusterState& cluster)
    {
        const osg::Vec3i& grid = cluster.mGrid;
        return (static_cast<std::uint32_t>(grid.x() * grid.y() * grid.z()) - firstCapped(cluster)) * sFarClusterLights;
    }

    void GpuScene::Vk::uploadClusters(const ClusterState& cluster)
    {
        mClusterReady = false;
        mSlotGridCleared = false;
        mPointLightBytes = 0;
        mPointLightCount = cluster.mLights.size();
        std::uint32_t clusters = static_cast<std::uint32_t>(cluster.mGrid.x() * cluster.mGrid.y() * cluster.mGrid.z());
        bool shaped = clusters != 0;
        if (shaped && (cluster.mWorkGroup != sClusterWorkGroup || cluster.mPerCluster != sClusterLights))
        {
            Log(Debug::Warning) << "GPU cluster shape does not match the pipeline";
            shaped = false;
        }
        // Every drawn twin reads these buffers.
        if (!shaped)
            clusters = 1;
        // The dummy sits beyond every cluster box.
        SceneUtil::PointLight dummy{};
        dummy.mPosition = osg::Vec4f(0.f, 0.f, 1e30f, 1.f);
        const std::span<const SceneUtil::PointLight> lights = cluster.mLights.empty()
            ? std::span<const SceneUtil::PointLight>(&dummy, 1)
            : std::span<const SceneUtil::PointLight>(cluster.mLights);
        // Faded copies follow the lights.
        const VkDeviceSize lightBytes
            = (lights.size() + (shaped ? fadedCopies(cluster) : 0)) * sizeof(SceneUtil::PointLight);
        // Without a cull no light shades.
        const std::span<const std::uint32_t> counter = counterWords(lights, shaped);
        const VkBuffer grid = mLightGrid.mBuffer;
        const VkBuffer indices = mClusterIndex.mBuffer;
        bool grown = grow(mCluster, VkDeviceSize{ clusters } * sizeof(SceneUtil::Cluster));
        grown = grow(mPointLight, lightBytes) && grown;
        grown = grow(mLightGrid, VkDeviceSize{ clusters } * sizeof(SceneUtil::LightGrid)) && grown;
        grown = grow(mClusterIndex, VkDeviceSize{ clusters } * sClusterLights * sizeof(std::uint32_t)) && grown;
        grown = grow(mLightCounter, counter.size_bytes()) && grown;
        // cull.comp binds the masks, so the buffer must exist.
        grown = grow(mLightMask, sizeof(std::uint32_t)) && grown;
        const VkBuffer masks = mSlotGrid.mBuffer;
        grown = grow(mSlotGrid, sSlotHead + VkDeviceSize{ clusters } * sizeof(std::uint32_t)) && grown;
        const VkBuffer capsuleMasks = mCapsuleGrid.mBuffer;
        grown = grow(mCapsuleGrid, sCapsuleHead + VkDeviceSize{ clusters } * 2 * sizeof(std::uint32_t)) && grown;
        grown = grow(mClusterBound, mBoundHead + VkDeviceSize{ clusters } * sizeof(SceneUtil::ClusterBound)) && grown;
        const auto tiles = static_cast<VkDeviceSize>(std::max(cluster.mGrid.x() * cluster.mGrid.y(), 1));
        grown = grow(mBoundWork, (4 + 2 * tiles) * sizeof(std::uint32_t)) && grown;
        if (!grown)
        {
            Log(Debug::Warning) << "GPU cluster buffers exceed the budget";
            return;
        }
        // A draw reads it before any cull.
        if (mLightGrid.mBuffer != grid)
            zero(mLightGrid, 0, mLightGrid.mCapacity);
        if (mClusterIndex.mBuffer != indices)
            zero(mClusterIndex, 0, mClusterIndex.mCapacity);
        // A clear mask leaves every slot tested.
        mSlotGridCleared = mSlotGrid.mBuffer != masks;
        if (mSlotGridCleared)
        {
            zero(mSlotGrid, 0, mSlotGrid.mCapacity);
            // The planes land over the fill.
            barrier();
        }
        upload(mSlotGrid, 0, mLocalPlanes.data(), mLocalPlanes.size() * sizeof(osg::Vec4f));
        uploadCapsules(cluster, clusters, shaped, capsuleMasks != mCapsuleGrid.mBuffer);
        upload(mPointLight, 0, lights.data(), lights.size() * sizeof(SceneUtil::PointLight));
        upload(mLightCounter, 0, counter.data(), counter.size_bytes());
        // The cull queues tiles with long lists.
        zero(mBoundWork, 0, mBoundWork.mCapacity);
        mPointLightBytes = lightBytes;
        mLightSpan = static_cast<std::uint32_t>(lights.size());
        mCapFirst = shaped ? firstCapped(cluster) : clusters;
        // Masks hold a head, then one word per light.
        const std::size_t words = cluster.mMasks.size();
        const std::size_t listed = cluster.mLights.size();
        mCapMaskHead = words > listed ? static_cast<std::uint32_t>(words - listed) : ~0u;
        mClusterCount = clusters;
        mClusterReady = shaped;
    }

    void GpuScene::Vk::uploadCapsules(const ClusterState& cluster, std::uint32_t clusters, bool shaped, bool fresh)
    {
        mCapsuleCount = 0;
        // A clear mask leaves every capsule tested.
        if (fresh)
        {
            zero(mCapsuleGrid, 0, mCapsuleGrid.mCapacity);
            // The header lands over the fill.
            barrier();
        }
        const std::size_t live
            = shaped ? std::min<std::size_t>(mCapsules.size(), Vulkan::Bindings::sAmbientCapsules) : 0;
        // The cull writes masks only below the cluster count.
        const std::array<std::uint32_t, 4> header{ static_cast<std::uint32_t>(live), shaped ? clusters : 0, 0, 0 };
        upload(mCapsuleGrid, 0, header.data(), sizeof(header));
        if (live == 0)
            return;
        // View space is where the clusters are.
        const osg::Matrixd view = osg::Matrixd::inverse(cluster.mViewInverse);
        thread_local std::vector<SceneUtil::ActorCapsule> viewed;
        viewed.clear();
        for (const SceneUtil::ActorCapsule& capsule : std::span(mCapsules).first(live))
            viewed.push_back(viewCapsule(capsule, view));
        upload(mCapsuleGrid, sizeof(header), viewed.data(), viewed.size() * sizeof(SceneUtil::ActorCapsule));
        mCapsuleCount = static_cast<std::uint32_t>(live);
    }

    void GpuScene::Vk::flagReceivers(
        std::vector<GpuView>& views, std::span<const SunCaster> casters, const osg::Vec3d& origin) const
    {
        osg::Vec4f receivers(mCascadeDistance, 1.f, 0.f, 0.f);
        if (mFogWanted && mFogSize[2] != 0)
        {
            // Fog reads two slices behind a pixel, four cells beside.
            const float slice = std::pow(sFogVolumeRatio, 1.f / static_cast<float>(mFogSize[2]));
            receivers = osg::Vec4f(mCascadeDistance, 1.f / (slice * slice), 4.f / static_cast<float>(mFogSize[0]),
                4.f / static_cast<float>(mFogSize[1]));
        }
        // The search's texel floor, its gather and bilinear taps.
        constexpr double filterTexels = Clockwork::sSunNearest + 2.0;
        // World units the soft sun's search reaches.
        const float searched = 0.5f * Clockwork::sSunSpread * mCascadeSoftness * Clockwork::sSunTallest;
        for (const SunCaster& caster : casters)
        {
            GpuView& view = views[caster.mView];
            const osg::Vec3d offset = caster.mOrigin - origin;
            const double scale = caster.mTexels / (2.0 * filterTexels);
            const osg::Matrixf reach(
                osg::Matrixd::translate(-offset) * caster.mClip * osg::Matrixd::scale(scale, scale, 1.0));
            for (int column = 0; column < 4; ++column)
                view.mViewProj[column]
                    = osg::Vec4f(reach(column, 0), reach(column, 1), reach(column, 2), reach(column, 3));
            osg::Vec3d light = caster.mLight;
            light.normalize();
            view.mMeta[1] |= 2u | (caster.mCascade << 2) | (mSweepSegments << 8);
            view.mParams = osg::Vec4f(view.mParams.x(), static_cast<float>(offset.x()), static_cast<float>(offset.y()),
                static_cast<float>(offset.z()));
            // The far origin's rounding, the normal offset, the search.
            view.mSweep = osg::Vec4f(osg::Vec3f(light), 1.f + mCascadeNormalOffset + searched);
            view.mReceivers = receivers;
        }
    }

    void GpuScene::Vk::cullClusters(const ClusterState& cluster)
    {
        // Infinite corners hold no point until the depth pass.
        constexpr std::uint32_t infinity = 0x7f800000u;
        vkCmdFillBuffer(mDevice.mRing->commands(), mClusterBound.mBuffer, 0, mClusterBound.mCapacity, infinity);
        if (!mClusterReady)
        {
            // The upload already cleared a fresh buffer.
            if (!mSlotGridCleared)
                zero(mSlotGrid, sSlotHead, mSlotGrid.mCapacity - sSlotHead);
            return;
        }
        const bool inlineLists = mLightSpan < 32;
        const bool cpuLists
            = inlineLists || (!mDevice.mDevice->caps().mTimestamps && mLightSpan <= SceneUtil::sClusterBoundLights);
        if (mClusterProjection != cluster.mProjection || mClusterFar != cluster.mFar || mClusterGrid != cluster.mGrid)
        {
            Log(Debug::Info) << "Cluster light lists: " << (cpuLists ? "CPU, " : "GPU, ") << mLightSpan << " lights";
            mClusterProjection = cluster.mProjection;
            mClusterFar = cluster.mFar;
            mClusterGrid = cluster.mGrid;
            mCpuClusters.clear();
            // The boxes come from the unreversed perspective.
            double fovy = 0;
            double aspect = 0;
            double near = 0;
            double far = 0;
            cluster.mProjection.getPerspective(fovy, aspect, near, far);
            const osg::Matrixd projection = osg::Matrixd::perspective(fovy, aspect, near, cluster.mFar);
            ClusterBuildParams params{};
            writeMatrix(params.mInverseProjectionMatrix, osg::Matrixd::inverse(projection));
            for (int axis = 0; axis < 3; ++axis)
                params.mGridSize[axis] = static_cast<float>(cluster.mGrid[axis]);
            params.mNear = static_cast<float>(near);
            params.mScreenRes[0] = cluster.mScreenRes.x();
            params.mScreenRes[1] = cluster.mScreenRes.y();
            params.mClusterFar = cluster.mFar;
            mDevice.mRing->beginTimestamp("gpu.clusters");
            dispatch(
                StageLightCluster, &params, sizeof(params), cluster.mGrid.x(), cluster.mGrid.y(), cluster.mGrid.z());
            mDevice.mRing->endTimestamp();
            barrier();
        }
        LightCullParams params{};
        params.mCapShape[0] = mLightSpan;
        params.mCapShape[1] = mCapFirst;
        params.mCapShape[2] = sFarClusterLights;
        params.mCapShape[3] = mCapMaskHead;
        params.mBoundShape[0] = SceneUtil::sClusterBoundLights;
        params.mBoundShape[1] = static_cast<std::uint32_t>(cluster.mGrid.x() * cluster.mGrid.y());
        params.mCapBand = std::log2(sFarClusterBand);
        if (cpuLists)
        {
            CLOCKWORK_SCOPE("clockwork.lightcull");
            thread_local std::vector<SceneUtil::LightGrid> grid;
            thread_local std::vector<std::uint32_t> indices;
            grid.resize(mClusterCount);
            indices.clear();
            if (mCpuClusters.empty())
            {
                mCpuClusters.resize(mClusterCount);
                double fovy = 0;
                double aspect = 0;
                double near = 0;
                double far = 0;
                cluster.mProjection.getPerspective(fovy, aspect, near, far);
                const osg::Matrixf inverse(
                    osg::Matrixd::inverse(osg::Matrixd::perspective(fovy, aspect, near, cluster.mFar)));
                const auto ray = [&](int x, int y) {
                    osg::Vec4f point(2.f * x / cluster.mGrid.x() - 1.f, 2.f * y / cluster.mGrid.y() - 1.f, -1.f, 1.f);
                    point = point * inverse;
                    return osg::Vec3f(point.x(), point.y(), point.z()) / point.w();
                };
                for (int z = 0; z < cluster.mGrid.z(); ++z)
                {
                    const float first = static_cast<float>(near)
                        * std::pow(cluster.mFar / static_cast<float>(near), static_cast<float>(z) / cluster.mGrid.z());
                    const float last = static_cast<float>(near)
                        * std::pow(
                            cluster.mFar / static_cast<float>(near), static_cast<float>(z + 1) / cluster.mGrid.z());
                    for (int y = 0; y < cluster.mGrid.y(); ++y)
                        for (int x = 0; x < cluster.mGrid.x(); ++x)
                        {
                            const osg::Vec3f lo = ray(x, y);
                            const osg::Vec3f hi = ray(x + 1, y + 1);
                            const osg::Vec3f loNear = lo * (first / -lo.z());
                            const osg::Vec3f loFar = lo * (last / -lo.z());
                            const osg::Vec3f hiNear = hi * (first / -hi.z());
                            const osg::Vec3f hiFar = hi * (last / -hi.z());
                            osg::Vec3f minimum;
                            osg::Vec3f maximum;
                            for (int axis = 0; axis < 3; ++axis)
                            {
                                minimum[axis] = std::min(loNear[axis], loFar[axis]);
                                maximum[axis] = std::max(hiNear[axis], hiFar[axis]);
                            }
                            const std::size_t cell = x + cluster.mGrid.x() * (y + cluster.mGrid.y() * z);
                            mCpuClusters[cell] = { osg::Vec4f(minimum, 0.f), osg::Vec4f(maximum, 0.f) };
                        }
                }
            }
            std::uint32_t count = 0;
            for (std::size_t cell = 0; cell < mCpuClusters.size(); ++cell)
            {
                const SceneUtil::Cluster& box = mCpuClusters[cell];
                const auto offset = static_cast<std::uint32_t>(indices.size());
                std::uint32_t mask = 0;
                for (std::size_t lightIndex = 0; lightIndex < cluster.mLights.size(); ++lightIndex)
                {
                    const SceneUtil::PointLight& light = cluster.mLights[lightIndex];
                    if (light.mDiffuse.r() < 0.f || light.mDiffuse.g() < 0.f || light.mDiffuse.b() < 0.f)
                        continue;
                    float distance = 0.f;
                    for (int axis = 0; axis < 3; ++axis)
                    {
                        const float centre = light.mPosition[axis];
                        const float away = std::clamp(centre, box.mMinPoint[axis], box.mMaxPoint[axis]) - centre;
                        distance += away * away;
                    }
                    if (distance <= light.mRadius * light.mRadius)
                    {
                        if (inlineLists)
                            mask |= std::uint32_t{ 1 } << lightIndex;
                        else
                            indices.push_back(static_cast<std::uint32_t>(lightIndex));
                    }
                }
                // The offset's high bit marks an inline light set.
                grid[cell] = inlineLists
                    ? SceneUtil::LightGrid{ mask | 0x80000000u, static_cast<std::uint32_t>(std::popcount(mask)) }
                    : SceneUtil::LightGrid{ offset, static_cast<std::uint32_t>(indices.size()) - offset };
                count += grid[cell].mCount;
            }
            uploadBarrier();
            upload(mLightGrid, 0, grid.data(), grid.size() * sizeof(grid[0]));
            if (!indices.empty())
                upload(mClusterIndex, 0, indices.data(), indices.size() * sizeof(indices[0]));
            upload(mLightCounter, 0, &count, sizeof(count));
        }
        else
        {
            mDevice.mRing->beginTimestamp("gpu.lightcull");
            dispatch(StageLightGrid, &params, sizeof(params), mClusterCount, 1);
            mDevice.mRing->endTimestamp();
        }

        // Fragments skip the grid without slots.
        if (!mLocalPlanes.empty() || mCapsuleCount != 0)
        {
            SlotMaskParams slots{};
            writeMatrix(slots.mViewInverse, cluster.mViewInverse);
            slots.mShape[0] = static_cast<float>(mClusterCount);
            slots.mShape[1] = static_cast<float>(mLocalPlanes.size() / SceneUtil::sSlotPlanes);
            slots.mShape[2] = mLocalFloor;
            slots.mShape[3] = static_cast<float>(mCapsuleCount);
            mDevice.mRing->beginTimestamp("gpu.slotmask");
            // Both stages only read the cluster boxes.
            dispatch(
                StageSlotMask, &slots, sizeof(slots), (mClusterCount + sClusterWorkGroup - 1) / sClusterWorkGroup, 1);
            mDevice.mRing->endTimestamp();
            if (mWantSlotGrid.exchange(false, std::memory_order_relaxed))
                copySlotGrid();
        }
        barrier();
    }

    void GpuScene::Vk::copySlotGrid()
    {
        SlotGridRead& read = mSlotGridRead;
        read.mPending = false;
        if (mSlotGrid.mBuffer == VK_NULL_HANDLE || mClusterCount == 0)
            return;
        const VkDeviceSize bytes
            = std::min(mSlotGrid.mCapacity, sSlotHead + VkDeviceSize{ mClusterCount } * sizeof(std::uint32_t));
        if (read.mBytes < bytes && !growReadback(read, bytes, "gpu slot grid readback"))
            return;
        // The mask stage wrote the words this frame.
        barrier();
        VkBufferCopy region{};
        region.size = bytes;
        vkCmdCopyBuffer(mDevice.mRing->commands(), mSlotGrid.mBuffer, read.mBuffer, 1, &region);
        barrier();
        read.mWords = static_cast<std::uint32_t>(bytes / sizeof(std::uint32_t));
        read.mPending = true;
    }

    void GpuScene::Vk::cullReflectionLights(const ClusterState& cluster, std::uint32_t view)
    {
        mReflectionLights.mReady = false;
        // Only an equal projection shares the boxes.
        if (!mClusterReady || cluster.mProjection != mClusterProjection || cluster.mFar != mClusterFar
            || cluster.mGrid != mClusterGrid)
            return;
        cullViewLights(cluster, view, mReflectionLights, Clockwork::sReflectionView, "reflection light set",
            "gpu.lightcull.reflection");
    }

    void GpuScene::Vk::cullViewLights(const ClusterState& cluster, std::uint32_t view, ReflectionLights& target,
        std::size_t drawView, const char* name, const char* scope)
    {
        target.mReady = false;
        if (!mClusterReady)
            return;
        SceneUtil::PointLight dummy{};
        dummy.mPosition = osg::Vec4f(0.f, 0.f, 1e30f, 1.f);
        const std::span<const SceneUtil::PointLight> lights = cluster.mLights.empty()
            ? std::span<const SceneUtil::PointLight>(&dummy, 1)
            : std::span<const SceneUtil::PointLight>(cluster.mLights);
        const VkDeviceSize lightBytes = (lights.size() + fadedCopies(cluster)) * sizeof(SceneUtil::PointLight);
        const bool fits
            = cluster.mProjection == mClusterProjection && cluster.mFar == mClusterFar && cluster.mGrid == mClusterGrid;
        const std::span<const std::uint32_t> counter = counterWords(lights, fits);
        const VkBuffer grid = target.mLightGrid.mBuffer;
        const VkBuffer indices = target.mClusterIndex.mBuffer;
        bool grown = grow(target.mPointLight, lightBytes);
        grown = grow(target.mLightGrid, VkDeviceSize{ mClusterCount } * sizeof(SceneUtil::LightGrid)) && grown;
        grown = grow(target.mClusterIndex, VkDeviceSize{ mClusterCount } * sClusterLights * sizeof(std::uint32_t))
            && grown;
        grown = grow(target.mLightCounter, counter.size_bytes()) && grown;
        if (!grown)
            return;
        // A draw reads it before any cull.
        if (target.mLightGrid.mBuffer != grid)
            zero(target.mLightGrid, 0, target.mLightGrid.mCapacity);
        if (target.mClusterIndex.mBuffer != indices)
            zero(target.mClusterIndex, 0, target.mClusterIndex.mCapacity);
        upload(target.mPointLight, 0, lights.data(), lights.size_bytes());
        upload(target.mLightCounter, 0, counter.data(), counter.size_bytes());
        target.mPointLightBytes = lightBytes;
        target.mView = view;
        target.mReady = true;
        // Another projection's boxes fit nothing: no lights.
        if (!fits)
        {
            if (target.mLightGrid.mBuffer == grid)
                zero(target.mLightGrid, 0, target.mLightGrid.mCapacity);
            barrier();
            return;
        }
        barrier();

        const VkCommandBuffer commands = mDevice.mRing->commands();
        const VkPipelineLayout layout = mDevice.mLayouts->pipeline();
        const VkDescriptorSet set = writeFrameSet(mInstance, mSkinSource, name, drawView, std::nullopt);
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
        LightCullParams params{};
        params.mCapShape[0] = static_cast<std::uint32_t>(lights.size());
        params.mCapShape[1] = firstCapped(cluster);
        params.mCapShape[2] = sFarClusterLights;
        // No shadow reaches these views, so no mask copies.
        params.mCapShape[3] = ~0u;
        // Only the main view's lists take boxes.
        params.mBoundShape[0] = ~0u;
        params.mBoundShape[1] = static_cast<std::uint32_t>(cluster.mGrid.x() * cluster.mGrid.y());
        params.mCapBand = std::log2(sFarClusterBand);
        mDevice.mRing->beginTimestamp(scope);
        dispatch(StageLightGrid, &params, sizeof(params), mClusterCount, 1);
        mDevice.mRing->endTimestamp();
        barrier();
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &mComputeSet, 0, nullptr);
    }

    bool GpuScene::formPoses(const PoseSource& source)
    {
        Vk& vk = *mVk;
        if (source.mTasks.empty() || source.mCount == 0 || !vk.mRunnable[Vk::StagePose])
            return true;
        if (!vk.grow(vk.mSkinMatrix, VkDeviceSize{ source.mCount } * sizeof(GpuSkinMatrix), 0, false)
            || vk.stream(vk.mPoseTask, source.mTasks.data(), source.mTasks.size() * sizeof(GpuPoseTask)) == 0
            || vk.stream(vk.mPoseSource, source.mMatrices.data(), source.mMatrices.size() * sizeof(GpuSkinMatrix)) == 0)
            return false;
        vk.barrier();
        vk.bindFrame();
        const std::uint32_t groups = (source.mWidest + sSkinGroupSize - 1) / sSkinGroupSize;
        vk.mDevice.mRing->beginTimestamp("gpu.palette");
        for (std::size_t base = 0; base < source.mTasks.size(); base += sMaxTaskGroups)
        {
            const PoseParams params{ vk.mPoseTask.mAddress, vk.mPoseSource.mAddress, vk.mRigRecord.mAddress,
                vk.mRigBone.mAddress, static_cast<std::uint32_t>(base) };
            const auto count = static_cast<std::uint32_t>(std::min(sMaxTaskGroups, source.mTasks.size() - base));
            vk.dispatch(Vk::StagePose, &params, sizeof(params), groups, count);
        }
        vk.mDevice.mRing->endTimestamp();
        vk.barrier();
        return true;
    }

    bool GpuScene::runSkin(const std::vector<GpuSkinTask>& tasks, std::uint32_t maxVertices)
    {
        Vk& vk = *mVk;
        if (tasks.empty() || maxVertices == 0 || !vk.mRunnable[Vk::StageSkin])
            return true;
        if (vk.stream(vk.mSkinTask, tasks.data(), tasks.size() * sizeof(GpuSkinTask)) == 0)
            return false;
        vk.barrier();

        vk.bindFrame();
        const SkinParams params{ vk.mVertex.mAddress };
        vk.mDevice.mRing->beginTimestamp("gpu.skin");
        vk.dispatch(Vk::StageSkin, &params, sizeof(params), (maxVertices + sSkinGroupSize - 1) / sSkinGroupSize,
            static_cast<std::uint32_t>(tasks.size()));
        vk.mDevice.mRing->endTimestamp();
        vk.barrier();
        return true;
    }

    bool GpuScene::applyRaySkin(const RayBatch& batch)
    {
        if (batch.mSkins.empty())
            return true;
        std::vector<GpuSkinTask> tasks;
        std::uint32_t maxVertices = 0;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            for (const RaySkin& skin : batch.mSkins)
            {
                if (skin.mMesh >= mMeshes.size() || skin.mCount == 0)
                    return false;
                const Mesh& mesh = mMeshes[skin.mMesh];
                const auto registered = mSkinMeshes.find(skin.mMesh);
                if (mesh.mGeometry.get() != skin.mGeometry.get() || mesh.mBaseVertex < 0 || mesh.mFailed
                    || registered == mSkinMeshes.end() || registered->second.mBoneCount + 1 != skin.mCount)
                    return false;
                unsigned int flags = 0;
                if (skin.mGeometry->getNormalArray() != nullptr)
                    flags |= 1;
                if (dynamic_cast<const osg::Vec4Array*>(skin.mGeometry->getTexCoordArray(7)) != nullptr)
                    flags |= 2;
                if (mesh.mWide)
                    flags |= 4;
                const std::uint32_t vertices = mesh.mVertexCount >> (mesh.mWide ? 1 : 0);
                tasks.push_back(
                    { mesh.mSourceOffset, static_cast<std::uint32_t>(mesh.mBaseVertex), vertices, skin.mFirst, flags });
                maxVertices = std::max(maxVertices, vertices);
            }
        }
        return runSkin(tasks, maxVertices);
    }

    bool GpuScene::runRay(std::shared_ptr<RayBatch>& batch)
    {
        Vk& vk = *mVk;
        if (!vk.mRunnable[Vk::StageRay] || batch->mTasks.empty())
            return false;
        if (!applyRaySkin(*batch))
            return false;

        if (vk.stream(vk.mRay, batch->mRays.data(), batch->mRays.size() * sizeof(RayBatch::GpuRay)) == 0
            || vk.stream(vk.mRayTask, batch->mTasks.data(), batch->mTasks.size() * sizeof(RayBatch::GpuTask)) == 0)
            return false;
        RayBatch::GpuHit empty{};
        empty.mRatio = std::numeric_limits<std::uint32_t>::max();
        empty.mTask = std::numeric_limits<std::uint32_t>::max();
        empty.mTriangle = std::numeric_limits<std::uint32_t>::max();
        const std::vector<RayBatch::GpuHit> initial(batch->mRequests.size(), empty);
        if (vk.stream(vk.mHit, initial.data(), initial.size() * sizeof(RayBatch::GpuHit)) == 0)
            return false;
        vk.barrier();

        const std::uint32_t triangleGroups = (batch->mMaxTriangles + sSkinGroupSize - 1) / sSkinGroupSize;
        vk.mDevice.mRing->beginTimestamp("gpu.ray");
        for (std::uint32_t pass = 0; pass < 2; ++pass)
        {
            for (std::size_t base = 0; base < batch->mTasks.size(); base += sMaxTaskGroups)
            {
                RaycastParams params{};
                params.mVertexBuffer = vk.mVertex.mAddress;
                params.mIndexBuffer = vk.mIndex.mAddress;
                params.mRayBuffer = vk.mRay.mAddress;
                params.mTaskBuffer = vk.mRayTask.mAddress;
                params.mHitBuffer = vk.mHit.mAddress;
                params.mRayPass = pass;
                params.mTaskBase = static_cast<std::uint32_t>(base);
                const std::uint32_t count
                    = static_cast<std::uint32_t>(std::min(sMaxTaskGroups, batch->mTasks.size() - base));
                vk.dispatch(Vk::StageRay, &params, sizeof(params), triangleGroups, count);
            }
            vk.barrier();
        }
        vk.mDevice.mRing->endTimestamp();
        vk.mRayBatch = std::move(batch);
        vk.mRayValue = vk.pending();
        return true;
    }

    void GpuScene::finishFrame()
    {
        Vk& vk = *mVk;
        // A seeded frame copies after its resolve.
        if (!vk.mSeed.mSeeded)
            vk.copyCounts(vk.mDispatched);
        vk.mStagingHigh = std::max(vk.mStagingHigh, vk.mUploadBytes);
        const unsigned int frame = mDispatchFrame;
        Vk::Tally& stored = vk.mReadback[vk.mSlotIndex].mTally;
        stored.mCounted = false;
        if (vk.mCounting)
        {
            vk.mTally.mFrame = frame;
            vk.mTally.mCounted = true;
            std::swap(stored, vk.mTally);
        }
        if (mStats->collectStats("gpu_scene"))
        {
            std::size_t alive = 0;
            std::size_t cpu = 0;
            for (const GpuState::Weather& weather : weatherParticles())
            {
                alive += weather.mAlive;
                cpu += !weather.mFallback.empty();
            }
            mStats->setAttribute(frame, "weather_particles", static_cast<double>(alive));
            mStats->setAttribute(frame, "weather_cpu", static_cast<double>(cpu));
        }
        if (mStats->collectStats("gpu_scene"))
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            std::size_t visible = 0;
            std::size_t commands = 0;
            const std::size_t stride = vk.mCountBatches;
            for (std::size_t view = 0; stride != 0 && (view + 1) * stride <= vk.mCounts.size(); ++view)
            {
                std::size_t viewVisible = 0;
                std::size_t viewCommands = 0;
                for (std::size_t batch = 0; batch < stride; ++batch)
                {
                    const std::uint32_t count = vk.mCounts[view * stride + batch];
                    viewVisible += count;
                    const bool ordered = batch < mBatches.size() && mBatches[batch].mBucket < mBuckets.size()
                        && mBuckets[mBatches[batch].mBucket].mOrder != BinOrder::State;
                    viewCommands += ordered ? count : static_cast<std::size_t>(count != 0);
                }
                visible += viewVisible;
                commands += viewCommands;
                if (view >= sReportedViews)
                    continue;
                mStats->setAttribute(frame, sViewVisible[view], static_cast<double>(viewVisible));
                mStats->setAttribute(frame, sViewCommands[view], static_cast<double>(viewCommands));
                if (view >= vk.mDynamicViews.size())
                    continue;
                mStats->setAttribute(frame, sViewDynamic[view], static_cast<double>(vk.mDynamicViews[view].first));
                mStats->setAttribute(
                    frame, sViewDynamicCommands[view], static_cast<double>(vk.mDynamicViews[view].second));
            }
            mStats->setAttribute(frame, "instances_tested", static_cast<double>(vk.mTested));
            mStats->setAttribute(frame, "instances_visible", static_cast<double>(visible));
            mStats->setAttribute(frame, "commands", static_cast<double>(commands));
            mStats->setAttribute(frame, "view_slices", static_cast<double>(vk.mViewSlices.size()));
            // Absent rows read as zero.
            if (!vk.mHeldTouched.empty() || vk.mHeldViews != 0)
            {
                mStats->setAttribute(frame, "held_buckets", static_cast<double>(vk.mHeldTouched.size()));
                mStats->setAttribute(frame, "held_commands", static_cast<double>(vk.mHeldCommands));
                mStats->setAttribute(frame, "held_late", static_cast<double>(vk.mHeldLate));
                mStats->setAttribute(frame, "held_views", static_cast<double>(vk.mHeldViews));
            }
        }
        if (mStats->collectStats("resource"))
        {
            mStats->setAttribute(frame, "GPU upload bytes", static_cast<double>(vk.mUploadBytes));
            mStats->setAttribute(
                frame, "GPU view records", static_cast<double>(mViewRecords.exchange(0, std::memory_order_relaxed)));
            mStats->setAttribute(frame, "GPU resident scans",
                static_cast<double>(mResidentScans.exchange(0, std::memory_order_relaxed)));
        }
        vk.publish(*this);
    }

    std::optional<unsigned> GpuScene::viewSlice(const osg::Camera* camera) const
    {
        if (mVk == nullptr)
            return std::nullopt;
        for (std::size_t slice = 0; slice < mVk->mViewSlices.size(); ++slice)
            if (mVk->mViewSlices[slice].mCamera == camera)
                return static_cast<unsigned>(slice);
        return std::nullopt;
    }

    bool GpuScene::dispatching(const osg::Camera* camera) const
    {
        const std::lock_guard<std::mutex> lock(mMutex);
        return std::any_of(mDispatchingViews.begin(), mDispatchingViews.end(),
            [camera](const auto& entry) { return entry.first.first == camera; });
    }

    void GpuScene::finishRays()
    {
        Vk& vk = *mVk;
        if (vk.mRayBatch == nullptr || vk.mDevice.mRing->completed() < vk.mRayValue)
            return;
        const std::shared_ptr<RayBatch> batch = std::move(vk.mRayBatch);
        finishRay(mRayState, *batch, vk.mHit.mMapped, vk.mHit.mMapped != nullptr);
    }

    void GpuScene::Vk::dropTerrainPair()
    {
        mTerrainPairReady = false;
        if (mUniform.mMapped != nullptr)
        {
            auto* const bytes = static_cast<std::byte*>(mUniform.mMapped) + uniformBase(0) + sSceneOffset;
            const std::uint32_t ready = 0;
            std::memcpy(bytes + offsetof(SceneBlock, mTerrainPairReady), &ready, sizeof(ready));
        }
    }

    void GpuScene::Vk::writeUniforms(const Clockwork::DrawPass& pass, const ViewRecord& record)
    {
        static_assert(sizeof(ShadowBlock) <= sShadowBlockBytes);
        static_assert(sizeof(SunBlock) <= sWideBlockBytes);
        const osg::Matrixd& view = record.mRelativeView;
        const osg::Matrixd& projection = pass.mProjection.has_value() ? *pass.mProjection : record.mProjection;
        if (mUniform.mMapped == nullptr)
            return;
        std::byte* const base = static_cast<std::byte*>(mUniform.mMapped) + uniformBase(Clockwork::drawView(pass));
        std::memset(base, 0, sUniformBytes);
        // A cascade keeps the light's depth direction.
        osg::Matrixd corrected = pass.mProjectionCorrected
            ? projection
            : projection * Clockwork::depthCorrection(!Clockwork::casting(pass));
        // Clamped maps shift window depth by a fixed step.
        if (const double bias = Clockwork::fixedDepthBias(pass.mCasting); bias != 0.0)
        {
            osg::Matrixd offset;
            offset(3, 2) = bias;
            corrected = corrected * offset;
        }

        ViewBlock viewBlock{};
        writeMatrix(viewBlock.mModelView, view);
        writeMatrix(viewBlock.mProjection, corrected);
        writeMatrix(viewBlock.mModelViewProjection, view * corrected);
        writeMatrix(viewBlock.mModelViewInverse, osg::Matrixd::inverse(view));
        writeVector(viewBlock.mClipPlane, pass.mClipPlane);
        // The normal matrix takes the inverse transpose.
        const osg::Matrixd inverse = osg::Matrixd::inverse(view);
        for (int column = 0; column < 3; ++column)
            for (int row = 0; row < 3; ++row)
                viewBlock.mNormal[column * 4 + row] = static_cast<float>(inverse(row, column));
        std::memcpy(base + sViewOffset, &viewBlock, sizeof(viewBlock));

        const Clockwork::SceneState& scene = pass.mScene;
        SceneBlock sceneBlock{};
        sceneBlock.mScreenRes[0] = static_cast<float>(pass.mWidth);
        sceneBlock.mScreenRes[1] = static_cast<float>(pass.mHeight);
        for (int axis = 0; axis < 3; ++axis)
            sceneBlock.mGridSize[axis] = static_cast<float>(record.mCluster.mGrid[axis]);
        sceneBlock.mNear = scene.mNear;
        sceneBlock.mFar = scene.mFar;
        sceneBlock.mSkyBlendingStart = scene.mSkyBlendingStart;
        sceneBlock.mPlayerPos[0] = scene.mPlayerPos.x();
        sceneBlock.mPlayerPos[1] = scene.mPlayerPos.y();
        sceneBlock.mPlayerPos[2] = scene.mPlayerPos.z();
        sceneBlock.mWindSpeed = scene.mWindSpeed;
        sceneBlock.mWaterHeight = scene.mWaterHeight;
        sceneBlock.mWaterEnabled = scene.mWaterEnabled ? 1u : 0u;
        writeMatrix(sceneBlock.mProjection, corrected);
        // Records hold positions relative to the view.
        const osg::Matrixd absolute = osg::Matrixd::translate(-record.mOrigin) * view;
        writeMatrix(sceneBlock.mView, absolute);
        writeMatrix(sceneBlock.mViewInverse, osg::Matrixd::inverse(absolute));
        sceneBlock.mSimulationTime = static_cast<float>(pass.mSimulationTime);
        sceneBlock.mDeltaFrameTime = scene.mDeltaFrameTime;
        if (Clockwork::drawView(pass) == 0 && !pass.mReflectionProbe)
        {
            if ((pass.mPhase == Clockwork::DrawPhase::All || pass.mPhase == Clockwork::DrawPhase::BeforeResolve
                    || pass.mPhase == Clockwork::DrawPhase::AfterResolve)
                && !Clockwork::casting(pass) && pass.mColourFormat != VK_FORMAT_R16G16B16A16_SFLOAT
                && pass.mColourFormat != VK_FORMAT_R32G32B32A32_SFLOAT)
                dropTerrainPair();
            sceneBlock.mTerrainPairReady = mTerrainPairReady;
            sceneBlock.mTerrainFadeTime = mTerrainFadeTime;
        }
        // Every view morphs terrain from the main eye.
        const osg::Vec3d lodEye = scene.mLodEye - record.mOrigin;
        for (int axis = 0; axis < 3; ++axis)
            sceneBlock.mLodEye[axis] = static_cast<float>(lodEye[axis]);
        sceneBlock.mLocationProfileFlags = scene.mLocationProfileFlags;
        if (record.mLocationProfileActive.has_value())
            sceneBlock.mLocationProfileFlags = (sceneBlock.mLocationProfileFlags & ~1u)
                | (*record.mLocationProfileActive ? 1u : 0u);
        std::memcpy(base + sSceneOffset, &sceneBlock, sizeof(sceneBlock));

        SunBlock sun{};
        writeVector(sun.mPosition, scene.mSunPosition * absolute);
        writeVector(sun.mDiffuse, scene.mSunDiffuse);
        writeVector(sun.mAmbient, scene.mSunAmbient);
        writeVector(sun.mSpecular, scene.mSunSpecular);
        // Other views keep vanilla's light.
        const std::size_t slice = Clockwork::drawView(pass);
        if (slice == 0 || slice == Clockwork::sReflectionView)
            sun.mWeather = Clockwork::weatherBlock(scene.mWeather, osg::Matrixd::inverse(absolute).getTrans(),
                pass.mHasDepthSpace ? &pass.mDepthSpace : nullptr);
        // Every view shades materials alike.
        writeVector(sun.mWeather.mMaterial, osg::Vec4f(mMaterialValues, 0.f));
        if ((slice == 0 || slice == Clockwork::sReflectionView) && scene.mWeather.mFootprintEnd > pass.mSimulationTime)
        {
            const VkDeviceSize offset = sFootprintOffset + mSlotIndex * sizeof(Clockwork::Footprints);
            sun.mWeather.mFootprints = mUniform.mAddress + offset;
            sun.mWeather.mFootprintEnd = scene.mWeather.mFootprintEnd;
            std::memcpy(static_cast<std::byte*>(mUniform.mMapped) + offset, scene.mWeather.mFootprints->data(),
                sizeof(Clockwork::Footprints));
        }
        if ((slice == 0 || slice == Clockwork::sReflectionView) && scene.mWeather.mSurfaceGrid != nullptr)
        {
            const auto& grid = scene.mWeather.mSurfaceGrid;
            const auto& covers = *scene.mWeather.mSurfaceCovers;
            Arena& arena = mSurfaceRegions[mSlotIndex];
            const VkDeviceSize cellBytes = grid->mCells.size() * sizeof(std::uint32_t);
            const VkDeviceSize coverOffset = (cellBytes + 15) & ~static_cast<VkDeviceSize>(15);
            if (!grow(arena, coverOffset + covers.size() * sizeof(Clockwork::SurfaceCover), 0, false))
                throw std::runtime_error("Regional surface allocation failed");
            if (mSurfaceGrids[mSlotIndex] != grid)
            {
                std::memcpy(arena.mMapped, grid->mCells.data(), cellBytes);
                mSurfaceGrids[mSlotIndex] = grid;
            }
            std::memcpy(static_cast<std::byte*>(arena.mMapped) + coverOffset, covers.data(),
                covers.size() * sizeof(Clockwork::SurfaceCover));
            std::copy(grid->mBounds.begin(), grid->mBounds.end(), sun.mWeather.mSurfaceBounds);
            sun.mWeather.mSurfaceCells = arena.mAddress;
            sun.mWeather.mSurfaceCovers = arena.mAddress + coverOffset;
        }
        // Every view reads the sun's penumbra.
        writeVector(sun.mWeather.mSunSoft, scene.mWeather.mSunSoft);
        std::memcpy(base + sSunOffset, &sun, sizeof(sun));

        FogBlock fog{};
        writeVector(fog.mColor, scene.mFogColour);
        writeVector(fog.mUnderwaterColor, scene.mUnderwaterFogColour);
        writeVector(fog.mAerial, scene.mAerial);
        fog.mStart = scene.mFogStart;
        fog.mEnd = scene.mFogEnd;
        fog.mUnderwaterStart = scene.mUnderwaterFogStart;
        fog.mUnderwaterEnd = scene.mUnderwaterFogEnd;
        // A negative depth keeps the distance range.
        fog.mDepth = -1;
        fog.mVisibility = scene.mVisibility;
        writeVector(fog.mGloom, scene.mFogGloom);
        for (std::size_t band = 0; band < scene.mFogDrift.size(); ++band)
            writeVector(fog.mDrift[band], scene.mFogDrift[band]);
        writeVector(fog.mWind, scene.mFogWind);
        writeVector(fog.mSun, scene.mFogSun);
        std::memcpy(base + sFogOffset, &fog, sizeof(fog));

        std::memcpy(base + sClusterOffset, &record.mCluster.mFar, sizeof(float));

        // A casting pass keeps the disabled values.
        const bool receives = !Clockwork::casting(pass);
        ShadowBlock shadow{};
        for (std::size_t cascade = 0; cascade < sShadowMatrices; ++cascade)
        {
            osg::Matrixf space;
            osg::Matrixf region;
            if (receives && cascade < pass.mShadows.size())
            {
                space = pass.mShadows[cascade].mShadowSpace;
                region = pass.mShadows[cascade].mValidRegion;
            }
            std::memcpy(shadow.mShadowSpace[cascade], space.ptr(), sizeof(shadow.mShadowSpace[cascade]));
            std::memcpy(shadow.mValidRegion[cascade], region.ptr(), sizeof(shadow.mValidRegion[cascade]));
        }
        shadow.mMaximumDistance = receives ? pass.mShadowDistance : 0.00001f;
        shadow.mFadeStart = receives ? pass.mShadowFade : 0.f;
        shadow.mLocalCount = receives ? pass.mLocalCount : 0;
        shadow.mLocalFloor = pass.mLocalFloor;
        shadow.mLocalReach[0] = pass.mLocalReach.x();
        shadow.mLocalReach[1] = pass.mLocalReach.y();
        shadow.mLocalReach[2] = pass.mLocalReach.z();
        shadow.mLocalBlockers = pass.mLocalBlockers ? 1u : 0u;
        shadow.mPeel = Clockwork::peeling(Clockwork::drawView(pass)) ? 1u : 0u;
        // Receivers stop at blockers; cascade passes split actors by it.
        shadow.mSunBlockerMargin = pass.mSunBlockerMargin;
        shadow.mWorldCount = receives ? pass.mWorldCount : 0;
        shadow.mAlbedoCells[0] = static_cast<std::int32_t>(pass.mAlbedoStride);
        shadow.mAlbedoCells[1] = static_cast<std::int32_t>(pass.mAlbedoFirst);
        shadow.mAlbedoCells[2] = static_cast<std::int32_t>(pass.mAlbedoRow);
        // Visible water colours the sun map's submerged cells.
        shadow.mAlbedoCells[3] = pass.mGiSun && scene.mWaterEnabled ? 1 : 0;
        shadow.mSunCasters = pass.mSunCasters ? 1u : 0u;
        // Overlays redraw movers late; stale poses must not shade them.
        const bool movers = pass.mWorldFace.has_value() && pass.mCamera != nullptr
            && SceneUtil::faceContent(*pass.mCamera) == SceneUtil::FaceContent::Movers;
        shadow.mMoverPush = movers ? sMoverPush : 0.f;
        if (receives)
        {
            std::memcpy(shadow.mFarSpace, pass.mFarSpace.ptr(), sizeof(shadow.mFarSpace));
            std::memcpy(shadow.mFarParams, pass.mFarParams.ptr(), sizeof(shadow.mFarParams));
            std::memcpy(shadow.mFarPrevious, pass.mFarPrevious.ptr(), sizeof(shadow.mFarPrevious));
        }
        std::memcpy(base + sShadowOffset, &shadow, sizeof(shadow));

        // View camera uniforms override block members by name.
        static constexpr std::array<ViewMember, 23> members{ {
            { "screenRes", sSceneOffset + offsetof(SceneBlock, mScreenRes), 8 },
            { "near", sSceneOffset + offsetof(SceneBlock, mNear), 4 },
            { "far", sSceneOffset + offsetof(SceneBlock, mFar), 4 },
            { "playerPos", sSceneOffset + offsetof(SceneBlock, mPlayerPos), 12 },
            { "windSpeed", sSceneOffset + offsetof(SceneBlock, mWindSpeed), 4 },
            { "skyBlendingStart", sSceneOffset + offsetof(SceneBlock, mSkyBlendingStart), 4 },
            { "waterHeight", sSceneOffset + offsetof(SceneBlock, mWaterHeight), 4 },
            { "waterEnabled", sSceneOffset + offsetof(SceneBlock, mWaterEnabled), 4 },
            { "isReflection", sSceneOffset + offsetof(SceneBlock, mIsReflection), 4 },
            { "useTreeAnim", sSceneOffset + offsetof(SceneBlock, mUseTreeAnim), 4 },
            // A view's own sun is already in view space.
            { "sun.position", sSunOffset + offsetof(SunBlock, mPosition), 16 },
            { "sun.diffuse", sSunOffset + offsetof(SunBlock, mDiffuse), 16 },
            { "sun.ambient", sSunOffset + offsetof(SunBlock, mAmbient), 16 },
            { "sun.specular", sSunOffset + offsetof(SunBlock, mSpecular), 16 },
            { "fog.color", sFogOffset + offsetof(FogBlock, mColor), 16 },
            { "fog.underwaterColor", sFogOffset + offsetof(FogBlock, mUnderwaterColor), 16 },
            { "fog.start", sFogOffset + offsetof(FogBlock, mStart), 4 },
            { "fog.end", sFogOffset + offsetof(FogBlock, mEnd), 4 },
            { "fog.underwaterStart", sFogOffset + offsetof(FogBlock, mUnderwaterStart), 4 },
            { "fog.underwaterEnd", sFogOffset + offsetof(FogBlock, mUnderwaterEnd), 4 },
            { "fog.depth", sFogOffset + offsetof(FogBlock, mDepth), 4 },
            { "maximumShadowMapDistance", sShadowOffset + offsetof(ShadowBlock, mMaximumDistance), 4 },
            { "shadowFadeStart", sShadowOffset + offsetof(ShadowBlock, mFadeStart), 4 },
        } };
        for (const Clockwork::ViewUniform& uniform : pass.mUniforms)
            for (const ViewMember& member : members)
                if (member.mName == uniform.mName)
                    std::memcpy(base + member.mOffset, uniform.mValue.data(), std::min(uniform.mBytes, member.mBytes));
        if (pass.mViewSlice.has_value())
        {
            std::memcpy(&fog, base + sFogOffset, sizeof(fog));
            // A camera's disabled fog also disables its aerial haze.
            if (fog.mDepth < 0.f && fog.mStart == fog.mEnd)
            {
                fog.mAerial[3] = -1.f;
                std::memcpy(base + sFogOffset, &fog, sizeof(fog));
            }
        }
    }

    bool GpuScene::prepareChunks(ViewRecord& record, std::span<GpuPlacement> placements, const osg::Vec4f& depthAxis,
        std::uint32_t view, bool orderFree, std::vector<OrderedItem>& ordered, bool slabbed) const
    {
        // Slabs cost the GPU more than few items save.
        if (slabbed)
        {
            std::size_t depthItems = 0;
            for (const ViewRecord::ChunkRef& reference : record.mChunks)
                if (reference.mSlot < mChunks.size() && mChunks[reference.mSlot].mGeneration == reference.mGeneration)
                    depthItems += mChunks[reference.mSlot].mDepthItems;
            slabbed = depthItems >= sSlabItems;
        }
        // Slabbed views take each chunk's depth and radius.
        thread_local std::vector<std::pair<osg::Vec2f, Id>> slabChunks;
        thread_local std::vector<float> centerDepths;
        slabChunks.clear();
        centerDepths.clear();
        const auto depthOf = [&depthAxis](const osg::Vec3f& center) {
            return -(
                center.x() * depthAxis.x() + center.y() * depthAxis.y() + center.z() * depthAxis.z() + depthAxis.w());
        };
        record.mChunkSwaps = false;
        std::size_t orderedOffset = 0;
        for (const ViewRecord::ChunkRef& reference : record.mChunks)
        {
            const std::size_t orderedCount = reference.mOrderedCount;
            assert(orderedOffset <= record.mOrdered.size());
            assert(orderedCount <= record.mOrdered.size() - orderedOffset);
            const std::span<const OrderedStatic> items
                = std::span<const OrderedStatic>(record.mOrdered).subspan(orderedOffset, orderedCount);
            orderedOffset += orderedCount;
            if (reference.mSlot >= mChunks.size() || reference.mSlot >= placements.size())
                continue;
            const Chunk& chunk = mChunks[reference.mSlot];
            if (chunk.mGeneration != reference.mGeneration)
                continue;
            GpuPlacement& placement = placements[reference.mSlot];
            if (placement.mMeta[0] == reference.mGeneration)
            {
                record.mChunkSwaps |= placement.mOffset.w() != 0.f;
                continue;
            }
            const osg::Vec3f& offset = reference.mOffset;
            // Views sharing the main eye crossfade swapped chunks.
            const float swap = record.mCrossfades
                ? mChunkFades.transparency({ reference.mSlot, reference.mGeneration }, mFadeTime)
                : 0.f;
            placement.mOffset = osg::Vec4f(offset, swap);
            record.mChunkSwaps |= swap != 0.f;
            placement.mMeta[0] = reference.mGeneration;
            if (orderFree || items.empty())
                continue;
            // Items test only the planes their chunk crosses.
            const std::optional<std::uint32_t> crossed = crossedPlanes(record.mPlanes, offset, reference.mRadius);
            if (!crossed)
                continue;
            if (slabbed && !chunk.mDepthBuckets.empty())
            {
                const float depth = depthOf(osg::Vec3f(chunk.mBounds.center() - chunk.mAnchor) + offset);
                const auto radius = static_cast<float>(chunk.mBounds.radius());
                if (std::isfinite(depth) && std::isfinite(radius))
                {
                    slabChunks.emplace_back(osg::Vec2f(depth, radius), reference.mSlot);
                    for (const DepthCenter& center : chunk.mDepthCenters)
                        centerDepths.push_back(depthOf(center.mCenter + offset));
                }
            }
            if (slabbed && !chunk.mTraversal)
                continue;
            for (const OrderedStatic& item : items)
            {
                // The main view stores these as layers.
                if (view == mVk->mTally.mMainView && mVk->layers(item.mBucket))
                    continue;
                if (slabbed && mBuckets[item.mBucket].mOrder == BinOrder::Depth)
                    continue;
                const osg::Vec3f center = item.mCenter + offset;
                if (*crossed != 0 && !intersectsPlanes(record.mPlanes, *crossed, center, item.mRadius))
                    continue;
                const float depth = depthOf(center);
                const Bucket& bucket = mBuckets[item.mBucket];
                if (bucket.mOrder == BinOrder::Depth && !std::isfinite(depth))
                    continue;
                ordered.push_back(OrderedItem{ item.mBucket, item.mInstance, view, 0, depth,
                    (reference.mOrder << 32) | (item.mInstance - chunk.mFirstInstance), DrawSource::Static,
                    bucket.mOrder, bucket.mBin, bucket.mNested, FadePhase::None, center.z() - item.mRadius,
                    center.z() + item.mRadius });
                ordered.back().mVertexCount = item.mVertexCount;
                ordered.back().mIndexCount = item.mIndexCount;
            }
        }
        if (slabChunks.empty())
            return false;
        // Log-spaced depth slabs span every slabbed chunk.
        float nearest = std::numeric_limits<float>::max();
        float farthest = 0.f;
        for (const auto& [span, slot] : slabChunks)
        {
            nearest = std::min(nearest, span.x() - span.y());
            farthest = std::max(farthest, span.x() + span.y());
        }
        nearest = std::max(nearest, sSlabNear);
        farthest = std::max(farthest, nearest * 2.f);
        const float scale = static_cast<float>(sSlabs) / std::log2(farthest / nearest);
        mVk->mSlabNear = nearest;
        mVk->mSlabScale = scale;
        mVk->mSlabAxis = depthAxis;
        // Mirrors gpuscene_slabs.comp; slab zero is farthest.
        const auto slabOf = [&](float depth) {
            const float step = std::log2(std::max(depth, nearest) / nearest) * scale;
            return sSlabs - 1 - static_cast<Id>(std::clamp(step, 0.f, static_cast<float>(sSlabs - 1)));
        };
        // Each slab draws the depth buckets of chunks reaching it.
        thread_local std::vector<std::uint32_t> marks;
        thread_local std::vector<Id> touched;
        marks.assign(mBuckets.size(), 0);
        touched.clear();
        for (const auto& [span, slot] : slabChunks)
        {
            // Padded so float rounding never drops a slab.
            const Id first = slabOf(span.x() + span.y() * 1.001f + 1.f);
            const Id last = slabOf(span.x() - span.y() * 1.001f - 1.f);
            const auto mask = static_cast<std::uint32_t>(
                ((std::uint64_t{ 1 } << (last + 1)) - 1) & ~((std::uint64_t{ 1 } << first) - 1));
            for (const Id bucket : mChunks[slot].mDepthBuckets)
            {
                if (bucket >= marks.size())
                    continue;
                if (marks[bucket] == 0)
                    touched.push_back(bucket);
                marks[bucket] |= mask;
            }
        }
        std::sort(touched.begin(), touched.end());
        // Item-weighted bucket depth per slab, from cell centers.
        thread_local std::vector<osg::Vec2f> weights;
        weights.assign(std::size_t{ sSlabs } * touched.size(), osg::Vec2f());
        std::size_t cursor = 0;
        for (const auto& [span, slot] : slabChunks)
        {
            for (const DepthCenter& center : mChunks[slot].mDepthCenters)
            {
                const float depth = centerDepths[cursor++];
                const auto found = std::lower_bound(touched.begin(), touched.end(), center.mBucket);
                if (found == touched.end() || *found != center.mBucket || !std::isfinite(depth))
                    continue;
                weights[slabOf(depth) * touched.size() + static_cast<std::size_t>(found - touched.begin())]
                    += osg::Vec2f(depth * center.mCount, center.mCount);
            }
        }
        thread_local std::vector<std::pair<float, Id>> slabBuckets;
        for (Id slab = 0; slab < sSlabs; ++slab)
        {
            const float depth = nearest * std::exp2((static_cast<float>(sSlabs - 1 - slab) + 0.5f) / scale);
            slabBuckets.clear();
            for (std::size_t position = 0; position < touched.size(); ++position)
            {
                if ((marks[touched[position]] & (std::uint32_t{ 1 } << slab)) == 0)
                    continue;
                const osg::Vec2f& weight = weights[slab * touched.size() + position];
                slabBuckets.emplace_back(weight.y() > 0.f ? weight.x() / weight.y() : depth, touched[position]);
            }
            // Farther buckets first, as their items would sort.
            std::sort(slabBuckets.begin(), slabBuckets.end(), [](const auto& left, const auto& right) {
                return left.first > right.first || (left.first == right.first && left.second < right.second);
            });
            std::size_t index = 0;
            for (const auto& [bucketDepth, bucketId] : slabBuckets)
            {
                const Bucket& bucket = mBuckets[bucketId];
                ordered.push_back(
                    OrderedItem{ bucketId, sInvalid, view, 0, depth, (std::uint64_t{ slab } << 32) | index++,
                        DrawSource::Static, BinOrder::Depth, bucket.mBin, bucket.mNested });
                ordered.back().mSlab = slab;
            }
        }
        return true;
    }

    bool GpuScene::joinsOrdered(const OrderedItem& previous, const OrderedItem& item)
    {
        return previous.mSlab == sInvalid && item.mSlab == sInvalid && previous.mBucket == item.mBucket
            && previous.mSource == item.mSource && previous.mFade == item.mFade && previous.mSide == item.mSide
            && previous.mCrossing == item.mCrossing && previous.mLocalSlots == item.mLocalSlots
            && previous.mEffect == item.mEffect && previous.mBin == item.mBin && previous.mNested == item.mNested
            && previous.mCommand + 1 == item.mCommand;
    }

    void GpuScene::collectOrderedRuns(const std::vector<OrderedItem>& view, std::vector<std::uint32_t>& starts)
    {
        starts.clear();
        for (std::size_t at = 0; at < view.size(); ++at)
            if (at == 0 || !joinsOrdered(view[at - 1], view[at]))
                starts.push_back(static_cast<std::uint32_t>(at));
        starts.push_back(static_cast<std::uint32_t>(view.size()));
    }

    bool GpuScene::streamOrder(std::vector<std::vector<OrderedItem>>& ordered)
    {
        thread_local std::vector<GpuOrder> records;
        thread_local std::vector<std::pair<Id, std::uint32_t>> crossing;
        records.clear();
        mVk->mOrderedSpans.assign(ordered.size(), {});
        std::size_t viewIndex = 0;
        const auto farHalf = [](const OrderedItem& item) { return item.mCrossing && item.mSide == WaterSide::Far; };
        for (std::vector<OrderedItem>& view : ordered)
        {
            const auto first = static_cast<std::uint32_t>(records.size());
            crossing.clear();
            for (OrderedItem& item : view)
            {
                if (item.mSource != DrawSource::Static || farHalf(item) || item.mSlab != sInvalid)
                    continue;
                item.mCommand = mVk->mOrderedCommand + static_cast<std::uint32_t>(records.size());
                records.push_back(GpuOrder{ item.mInstance, item.mView });
                if (item.mCrossing)
                    crossing.emplace_back(item.mInstance, item.mCommand);
            }
            mVk->mOrderedSpans[viewIndex++]
                = { mVk->mOrderedCommand + first, static_cast<std::uint32_t>(records.size()) - first };
            if (crossing.empty())
                continue;
            // Both halves draw the one command.
            std::sort(crossing.begin(), crossing.end());
            for (OrderedItem& item : view)
            {
                if (item.mSource != DrawSource::Static || !farHalf(item))
                    continue;
                const auto sibling = std::lower_bound(crossing.begin(), crossing.end(), std::pair(item.mInstance, 0u));
                assert(sibling != crossing.end() && sibling->first == item.mInstance);
                item.mCommand = sibling->second;
            }
        }
        mVk->mOrderedRuns.resize(ordered.size());
        for (std::size_t index = 0; index < ordered.size(); ++index)
            collectOrderedRuns(ordered[index], mVk->mOrderedRuns[index]);
        if (records.empty())
            return true;
        if (mVk->stream(mVk->mOrder, records.data(), records.size() * sizeof(GpuOrder)) != 0)
            return true;
        mVk->mOrderedSpans.clear();
        return false;
    }

    void GpuScene::referenceOrder(std::vector<OrderedItem>& ordered, bool split)
    {
        std::sort(ordered.begin(), ordered.end(), [split](const OrderedItem& left, const OrderedItem& right) {
            const int leftGroup = binGroup(left.mNested, left.mBin);
            const int rightGroup = binGroup(right.mNested, right.mBin);
            if (leftGroup != rightGroup)
                return leftGroup < rightGroup;
            if (left.mBin != right.mBin)
                return left.mBin < right.mBin;
            if (split && left.mSide != right.mSide)
                return left.mSide < right.mSide;
            if (left.mOrder == BinOrder::Depth && left.mDepth != right.mDepth)
                return left.mDepth > right.mDepth;
            if (left.mIdentity != right.mIdentity)
                return left.mIdentity < right.mIdentity;
            if (left.mSource != right.mSource)
                return left.mSource < right.mSource;
            return left.mInstance < right.mInstance;
        });
    }

    void GpuScene::prepareOrder(std::vector<std::vector<OrderedItem>>& ordered, std::uint32_t mainView)
    {
        Vk& vk = *mVk;
        vk.mLayerSplit = false;
        // As classic's water-aware bin: beyond, surface, then near.
        const auto splitAtWater = [&vk](std::vector<OrderedItem>& items) {
            const auto surface = std::find_if(
                items.begin(), items.end(), [](const OrderedItem& item) { return item.mSide == WaterSide::Surface; });
            if (surface == items.end())
                return false;
            vk.mLayerSplit = true;
            vk.mLayerSplitBin = surface->mBin;
            vk.mLayerSplitNested = surface->mNested;
            // Heights are relative to the eye.
            const float height = surface->mLow;
            const int bin = surface->mBin;
            const bool nested = surface->mNested;
            const bool below = height > 0.f;
            const std::size_t count = items.size();
            for (std::size_t index = 0; index < count; ++index)
            {
                OrderedItem& item = items[index];
                if (item.mSide == WaterSide::Surface || item.mBin != bin || item.mNested != nested)
                    continue;
                const bool beyond = below ? item.mLow > height : item.mHigh < height;
                const bool eyeSide = below ? item.mHigh < height : item.mLow > height;
                item.mSide = beyond ? WaterSide::Far : WaterSide::Near;
                // As classic's clip planes: each half on its side.
                item.mCrossing = !beyond && !eyeSide;
                if (!item.mCrossing)
                    continue;
                OrderedItem farHalf = item;
                farHalf.mSide = WaterSide::Far;
                items.push_back(farHalf);
            }
            return true;
        };
        const auto tieLess = [](const OrderedItem& left, const OrderedItem& right) {
            if (left.mIdentity != right.mIdentity)
                return left.mIdentity < right.mIdentity;
            if (left.mSource != right.mSource)
                return left.mSource < right.mSource;
            return left.mInstance < right.mInstance;
        };
        constexpr std::size_t maxItems = std::size_t{ 1 } << 20;
        constexpr std::size_t maxRanks = std::size_t{ 1 } << 10;
        constexpr std::uint64_t indexMask = maxItems - 1;
        constexpr std::uint64_t digitMask = (std::uint64_t{ 1 } << 11) - 1;
        constexpr std::array<unsigned, 4> shifts{ 20, 31, 42, 53 };
        thread_local std::vector<std::pair<int, int>> ranks;
        thread_local std::vector<std::uint32_t> bucketRanks;
        thread_local std::vector<std::uint32_t> tieOrder;
        thread_local std::vector<std::uint64_t> keys;
        thread_local std::vector<std::uint64_t> scratch;
        thread_local std::vector<OrderedItem> sorted;
        thread_local std::array<std::array<std::uint32_t, 1 << 11>, shifts.size()> counts;

        for (std::size_t index = 0; index < ordered.size(); ++index)
        {
            std::vector<OrderedItem>& view = ordered[index];
            const bool split = index == mainView && splitAtWater(view);
            if (view.size() < 32 || view.size() > maxItems)
            {
                referenceOrder(view, split);
                continue;
            }

            ranks.clear();
            ranks.reserve(std::min(view.size(), maxRanks + 1));
            bucketRanks.assign(vk.mDynamicBuckets, sInvalid);
            for (std::uint32_t itemIndex = 0; itemIndex < view.size(); ++itemIndex)
            {
                const OrderedItem& item = view[itemIndex];
                if (bucketRanks[item.mBucket] != sInvalid)
                    continue;
                bucketRanks[item.mBucket] = itemIndex;
                const std::pair rank(binGroup(item.mNested, item.mBin), item.mBin);
                if (std::find(ranks.begin(), ranks.end(), rank) != ranks.end())
                    continue;
                ranks.push_back(rank);
                if (ranks.size() > maxRanks)
                    break;
            }
            if (ranks.size() > maxRanks)
            {
                referenceOrder(view, split);
                continue;
            }
            std::sort(ranks.begin(), ranks.end());
            for (std::uint32_t& rank : bucketRanks)
            {
                if (rank == sInvalid)
                    continue;
                const OrderedItem& item = view[rank];
                const auto found = std::lower_bound(
                    ranks.begin(), ranks.end(), std::pair(binGroup(item.mNested, item.mBin), item.mBin));
                rank = static_cast<std::uint32_t>(found - ranks.begin());
            }

            const auto tail = std::is_sorted_until(view.begin(), view.end(), tieLess);
            std::sort(tail, view.end(), tieLess);
            tieOrder.clear();
            tieOrder.reserve(view.size());
            std::size_t left = 0;
            std::size_t right = static_cast<std::size_t>(tail - view.begin());
            const std::size_t rightFirst = right;
            while (left < rightFirst && right < view.size())
            {
                if (tieLess(view[right], view[left]))
                    tieOrder.push_back(static_cast<std::uint32_t>(right++));
                else
                    tieOrder.push_back(static_cast<std::uint32_t>(left++));
            }
            while (left < rightFirst)
                tieOrder.push_back(static_cast<std::uint32_t>(left++));
            while (right < view.size())
                tieOrder.push_back(static_cast<std::uint32_t>(right++));

            keys.clear();
            keys.reserve(view.size());
            // Unsplit views need no side bits; top digits stay empty.
            const unsigned rankShift = split ? 34 : 32;
            for (const std::uint32_t itemIndex : tieOrder)
            {
                const OrderedItem& item = view[itemIndex];
                const std::uint64_t rank = bucketRanks[item.mBucket];
                const std::uint64_t side = split ? static_cast<std::uint64_t>(item.mSide) : 0;
                std::uint32_t depth = 0;
                if (item.mOrder == BinOrder::Depth)
                {
                    depth = std::bit_cast<std::uint32_t>(item.mDepth);
                    if ((depth << 1) == 0)
                        depth = 0;
                    depth = (depth & 0x80000000u) != 0 ? ~depth : depth ^ 0x80000000u;
                    depth = ~depth;
                }
                // Rank, water side, depth, then unsorted index.
                keys.push_back((((rank << rankShift) | (side << 32) | depth) << 20) | itemIndex);
            }

            scratch.resize(keys.size());
            // One read counts every digit; scattering never changes counts.
            for (std::array<std::uint32_t, 1 << 11>& digit : counts)
                digit.fill(0);
            for (const std::uint64_t key : keys)
                for (std::size_t digit = 0; digit < shifts.size(); ++digit)
                    ++counts[digit][(key >> shifts[digit]) & digitMask];
            // Stable digits preserve identity, source, and instance order.
            for (std::size_t digit = 0; digit < shifts.size(); ++digit)
            {
                const unsigned shift = shifts[digit];
                std::array<std::uint32_t, 1 << 11>& count = counts[digit];
                if (std::count_if(count.begin(), count.end(), [](std::uint32_t value) { return value != 0; }) < 2)
                    continue;
                std::uint32_t offset = 0;
                for (std::uint32_t& value : count)
                {
                    const std::uint32_t next = offset + value;
                    value = offset;
                    offset = next;
                }
                for (const std::uint64_t key : keys)
                    scratch[count[(key >> shift) & digitMask]++] = key;
                keys.swap(scratch);
            }

            sorted.clear();
            sorted.reserve(view.size());
            for (const std::uint64_t key : keys)
                sorted.push_back(view[key & indexMask]);
            view.swap(sorted);
        }
    }

    void GpuScene::collectRanges(
        std::uint32_t view, const Clockwork::DrawPass& pass, std::vector<PreparedRange>& ranges, bool* kept) const
    {
        const Vk& vk = *mVk;
        ranges.clear();
        if (kept != nullptr)
            *kept = false;
        if (pass.mReceiver != 0)
        {
            ranges = vk.mReceivers[pass.mReceiver - 1].mRanges;
            return;
        }
        // The main view stores its sorted blends as layers.
        const bool layering = vk.mLayersActive && view == vk.mTally.mMainView && Clockwork::drawView(pass) == 0;
        // The last round's plain particles read its kept layers.
        const bool fronting = layering && pass.mPhase == Clockwork::DrawPhase::AfterResolve;
        thread_local std::vector<PreparedRange> fronts;
        thread_local std::vector<std::size_t> frontAt;
        fronts.clear();
        frontAt.clear();
        bool layered = false;
        const bool storesActors = layering
            && (pass.mPhase == Clockwork::DrawPhase::BeforeResolve
                || pass.mPhase == Clockwork::DrawPhase::AfterResolve);
        const bool apart = vk.splits(view);
        // Effect particles trail each range and draw apart.
        const auto appendDynamic = [&](const Bucket& bucket, Id bucketId, DrawSource source, LayerRound round) {
            const auto [offset, count] = vk.dynamicRange(view, bucketId, source);
            const std::uint32_t effects = std::min(vk.dynamicEffects(view, bucketId, source), count);
            if (count != effects)
                ranges.push_back(PreparedRange{ bucket.mStateSet.get(), bucket.mProgram.get(), bucketId, offset,
                    count - effects, source, {}, FadePhase::None, round });
            if (effects == 0)
                return;
            ranges.push_back(PreparedRange{ bucket.mStateSet.get(), bucket.mProgram.get(), bucketId,
                offset + count - effects, effects, source, {}, FadePhase::None, round });
            ranges.back().mEffect = true;
        };
        const auto appendBucket = [&](Id bucketId) {
            const Bucket& bucket = mBuckets[bucketId];
            if (bucket.mProgram == nullptr)
                return;
            if (bucket.mCommandCount != 0)
            {
                ranges.push_back(PreparedRange{ bucket.mStateSet.get(), bucket.mProgram.get(), bucketId,
                    view * vk.mCommandCount + bucket.mCommandOffset, bucket.mCommandCount, DrawSource::Static, {} });
                ranges.back().mGate = vk.gate(view + 1, bucketId);
                ranges.back().mPacked = view != vk.mPackMainView;
            }
            // Fading statics follow, sharing the bucket's record.
            if (bucket.mCommandCount != 0 && apart && bucket.mSplitsFades)
            {
                ranges.back().mSplit = FadeSplit::Steady;
                PreparedRange fading = ranges.back();
                fading.mOffset = vk.mFadeCommand + view * vk.mCommandCount + bucket.mCommandOffset;
                fading.mGate = vk.fadeGate(view, bucketId);
                fading.mPacked = true;
                fading.mSplit = FadeSplit::Fading;
                ranges.push_back(fading);
            }
            appendDynamic(bucket, bucketId, DrawSource::Dynamic, LayerRound::None);
            appendDynamic(bucket, bucketId, DrawSource::Mutable, LayerRound::None);
        };
        const auto appendLayer = [&](Id bucketId, LayerRound round) {
            const std::size_t first = ranges.size();
            const Bucket& bucket = mBuckets[bucketId];
            if (bucket.mProgram == nullptr)
                return;
            if (bucket.mCommandCount != 0)
            {
                ranges.push_back(PreparedRange{ bucket.mStateSet.get(), bucket.mProgram.get(), bucketId,
                    view * vk.mCommandCount + bucket.mCommandOffset, bucket.mCommandCount, DrawSource::Static, {},
                    FadePhase::None, round });
                ranges.back().mGate = vk.gate(view + 1, bucketId);
                ranges.back().mPacked = view != vk.mPackMainView;
                ranges.back().mLocalWorld = bucketId >= vk.mLayerWorld.size() || vk.mLayerWorld[bucketId] != 0;
            }
            for (const DrawSource source : { DrawSource::Dynamic, DrawSource::Mutable })
                appendDynamic(bucket, bucketId, source, round);
            layered = layered || ranges.size() != first;
        };
        enum class Part
        {
            All,
            Beyond,
            Rest,
        };
        // The post depth takes a crossing draw once, whole.
        const bool whole = pass.mPhase == Clockwork::DrawPhase::TransparentDepth;
        // Joins a following command to the last range, or appends.
        const auto appendItem = [&](std::vector<PreparedRange>& list, const OrderedItem& item, std::uint8_t side,
                                    bool join, std::uint32_t count) {
            if (join && !list.empty())
            {
                PreparedRange& previous = list.back();
                if (!previous.mSlab && previous.mBucket == item.mBucket && previous.mSource == item.mSource
                    && previous.mFade == item.mFade && previous.mWaterSide == side
                    && previous.mLocalSlots == item.mLocalSlots && previous.mEffect == item.mEffect
                    && previous.mOffset + previous.mCount == item.mCommand)
                {
                    previous.mCount += count;
                    return true;
                }
            }
            const Bucket& bucket = mBuckets[item.mBucket];
            list.push_back(PreparedRange{ bucket.mStateSet.get(), bucket.mProgram.get(), item.mBucket, item.mCommand,
                count, item.mSource, {}, item.mFade, LayerRound::None, side });
            list.back().mLocalSlots = item.mLocalSlots;
            list.back().mEffect = item.mEffect;
            return false;
        };
        const auto appendOrdered = [&](int bin, bool nested, Part part) -> std::optional<std::size_t> {
            if (view >= vk.mOrderedItems.size())
                return std::nullopt;
            const std::vector<OrderedItem>& items = vk.mOrderedItems[view];
            std::vector<std::vector<std::uint32_t>>& runIndex = mVk->mOrderedRuns;
            if (view >= runIndex.size())
                runIndex.resize(vk.mOrderedItems.size());
            std::vector<std::uint32_t>& starts = runIndex[view];
            // Items placed without a stream pass get their runs here.
            if (starts.empty() || starts.back() != items.size())
                collectOrderedRuns(items, starts);
            // A run's items take every branch below alike.
            const std::span<const std::uint32_t> runs(starts.data(), starts.size() - 1);
            std::optional<std::size_t> firstActor;
            bool faded = false;
            bool compatible = true;
            const auto match = std::ranges::equal_range(
                runs, std::pair(binGroup(nested, bin), bin), {}, [&items](std::uint32_t start) {
                    const OrderedItem& item = items[start];
                    return std::pair(binGroup(item.mNested, item.mBin), item.mBin);
                });
            const std::size_t first = static_cast<std::size_t>(match.begin() - runs.begin());
            const std::size_t last = static_cast<std::size_t>(match.end() - runs.begin());
            // A fading actor's depth phase would hide fronts behind it.
            const bool pulls = fronting && std::none_of(match.begin(), match.end(), [&items](std::uint32_t start) {
                return items[start].mFade != FadePhase::None;
            });
            // Fronts sorted behind a depth-writing blend keep their place.
            std::size_t pulled = first;
            for (std::size_t run = last; pulls && run > first; --run)
                if (vk.sortedWrite(items[runs[run - 1]].mBucket)
                    && (part != Part::Rest || items[runs[run - 1]].mSide != WaterSide::Far))
                {
                    pulled = run;
                    break;
                }
            for (std::size_t run = first; run < last; ++run)
            {
                const OrderedItem& item = items[runs[run]];
                const std::uint32_t count = starts[run + 1] - starts[run];
                const bool beyond = item.mSide == WaterSide::Far;
                if ((part == Part::Beyond && !beyond) || (part == Part::Rest && beyond))
                    continue;
                if (whole && item.mCrossing && beyond)
                    continue;
                const Bucket& bucket = mBuckets[item.mBucket];
                if (bucket.mProgram == nullptr)
                    continue;
                if (item.mSlab != sInvalid)
                {
                    if (!vk.mSlabsPacked || view != vk.mSlabView || bucket.mCommandCount == 0)
                        continue;
                    ranges.push_back(PreparedRange{ bucket.mStateSet.get(), bucket.mProgram.get(), item.mBucket,
                        vk.mSlabCommand + item.mSlab * vk.mDepthCommandCount + bucket.mDepthOffset,
                        bucket.mCommandCount, DrawSource::Static, {} });
                    ranges.back().mGate = vk.slabGate(item.mSlab, bucket.mDepthIndex);
                    ranges.back().mSlab = true;
                    continue;
                }
                const std::uint8_t side = item.mCrossing && !whole ? (beyond ? 1 : 2) : 0;
                if (pulls && run >= pulled && vk.fronts(item.mBucket))
                {
                    // Each keeps its place among other ranges until placed.
                    const bool joins = !frontAt.empty() && frontAt.back() == ranges.size();
                    if (!appendItem(fronts, item, side, joins, count))
                        frontAt.push_back(ranges.size());
                    continue;
                }
                if (storesActors)
                {
                    const bool actor = item.mFade != FadePhase::None && item.mBucket < vk.mLayerKinds.size()
                        && vk.mLayerKinds[item.mBucket] != 0 && (vk.mLayerKinds[item.mBucket] & Vk::sLayerFront) == 0;
                    const bool surface = item.mSide == WaterSide::Surface && !firstActor.has_value();
                    compatible = compatible && (actor || surface);
                    if (actor && !firstActor.has_value())
                        firstActor = ranges.size();
                    faded = faded || (actor && item.mFade == FadePhase::Layer);
                }
                appendItem(ranges, item, side, true, count);
            }
            return storesActors && compatible && faded ? firstActor : std::nullopt;
        };
        const bool seeding = pass.mPhase == Clockwork::DrawPhase::PrepassSeed;
        if (seeding || pass.mPhase == Clockwork::DrawPhase::Prepass)
        {
            // The resolve leaves the rest apart.
            const bool split = !seeding && vk.mSeed.mSeeded;
            for (const Dispatcher& dispatcher : mDispatchers)
            {
                if (dispatcher.mOrder != BinOrder::State || !prepassBin(dispatcher.mKey.mMode, dispatcher.mKey.mNumber))
                    continue;
                for (const Id bucketId : dispatcher.mBuckets)
                {
                    const Bucket& bucket = mBuckets[bucketId];
                    if (bucket.mProgram == nullptr)
                        continue;
                    if (!(seeding ? prepassBucket(*bucket.mStateSet) : prepassRestBucket(*bucket.mStateSet)))
                        continue;
                    if (bucket.mCommandCount != 0)
                    {
                        // Cutouts skipped the seed depth; draw them all here.
                        const bool alpha = bucket.mStateSet->getAttribute(osg::StateAttribute::ALPHAFUNC) != nullptr;
                        const bool rest = split && !alpha;
                        const std::uint32_t base = rest ? vk.mSplitCommand : view * vk.mCommandCount;
                        ranges.push_back(PreparedRange{ bucket.mStateSet.get(), bucket.mProgram.get(), bucketId,
                            base + bucket.mCommandOffset, bucket.mCommandCount, DrawSource::Static, {} });
                        ranges.back().mGate = vk.gate(rest ? 0 : view + 1, bucketId);
                        ranges.back().mPacked = !rest && view != vk.mPackMainView;
                    }
                    if (seeding)
                        continue;
                    for (const DrawSource source : { DrawSource::Dynamic, DrawSource::Mutable })
                    {
                        const auto [offset, count] = vk.dynamicRange(view, bucketId, source);
                        if (count != 0)
                            ranges.push_back(PreparedRange{
                                bucket.mStateSet.get(), bucket.mProgram.get(), bucketId, offset, count, source, {} });
                    }
                }
            }
            return;
        }
        thread_local std::vector<const Dispatcher*> bins;
        bins.clear();
        for (const Dispatcher& dispatcher : mDispatchers)
            if (dispatcher.mKey.mMode != osg::StateSet::INHERIT_RENDERBIN_DETAILS)
                bins.push_back(&dispatcher);
        std::stable_sort(bins.begin(), bins.end(), [](const Dispatcher* left, const Dispatcher* right) {
            const int leftGroup = binGroup(left->mKey.mNested, left->mKey.mNumber);
            const int rightGroup = binGroup(right->mKey.mNested, right->mKey.mNumber);
            if (leftGroup != rightGroup)
                return leftGroup < rightGroup;
            return left->mKey.mNumber < right->mKey.mNumber;
        });
        const auto appendBin = [&](std::size_t first, std::size_t last) {
            layered = false;
            const std::string& name = bins[first]->mKey.mName;
            // Distortion draws only into its own target.
            if ((name == "Distortion") != (pass.mPhase == Clockwork::DrawPhase::Distortion))
                return;
            if (pass.mPhase == Clockwork::DrawPhase::TransparentDepth && name != "DepthSortedBin")
                return;
            const int number = bins[first]->mKey.mNumber;
            const bool nested = bins[first]->mKey.mNested;
            const int group = binGroup(nested, number);
            const bool beforeResolve = group < 3 || (group == 3 && number < MWRender::RenderBin_OpaqueResolve);
            if (firstPersonBin(number, name) != (pass.mPhase == Clockwork::DrawPhase::FirstPerson))
                return;
            const BinOrder order = bins[first]->mOrder;
            // Layers draw after their bin; other phases draw them plain.
            const auto queueLayers = [&](LayerRound round) {
                if (!layering || order == BinOrder::State)
                    return;
                for (std::size_t i = first; i < last; ++i)
                    for (const Id bucket : bins[i]->mBuckets)
                    {
                        if (!vk.layers(bucket))
                            continue;
                        if (round == LayerRound::None)
                            appendBucket(bucket);
                        else
                            appendLayer(bucket, round);
                    }
            };
            const bool waterBin = vk.mLayerSplit && number == vk.mLayerSplitBin && nested == vk.mLayerSplitNested;
            const bool ordered = order != BinOrder::State && !Clockwork::casting(pass);
            const auto appendBlends = [&](Part part, LayerRound round, bool gather = true) {
                const std::optional<std::size_t> firstActor = appendOrdered(number, nested, part);
                std::size_t lastOrdered = ranges.size();
                if (gather)
                    queueLayers(round);
                // Fading actors store even without other layers.
                if (firstActor.has_value())
                {
                    layered = true;
                    // The resolve fades stored bodies; alpha passes are moot.
                    const auto begin = ranges.begin() + static_cast<std::ptrdiff_t>(*firstActor);
                    const auto end = ranges.begin() + static_cast<std::ptrdiff_t>(lastOrdered);
                    const auto keptEnd = std::remove_if(begin, end, [](const PreparedRange& range) {
                        return range.mFade == FadePhase::Opacity || range.mFade == FadePhase::Cover;
                    });
                    lastOrdered -= static_cast<std::size_t>(end - keptEnd);
                    ranges.erase(keptEnd, end);
                    for (PreparedRange& range : std::span(ranges).subspan(*firstActor, lastOrdered - *firstActor))
                    {
                        if (range.mFade == FadePhase::Depth)
                            continue;
                        range.mLayer = range.mWaterSide == 1 ? LayerRound::Far
                            : range.mWaterSide == 2          ? LayerRound::Near
                                                             : LayerRound::All;
                    }
                    std::rotate(ranges.begin() + static_cast<std::ptrdiff_t>(*firstActor),
                        ranges.begin() + static_cast<std::ptrdiff_t>(lastOrdered), ranges.end());
                }
            };
            if (pass.mPhase == Clockwork::DrawPhase::BeforeResolve && !beforeResolve)
            {
                // Draws beyond the water reach the opaque copy.
                if (ordered)
                    appendBlends(Part::Beyond, LayerRound::Far, waterBin);
                else if (waterBin)
                    queueLayers(LayerRound::Far);
                return;
            }
            if (pass.mPhase == Clockwork::DrawPhase::AfterResolve && beforeResolve)
                return;
            if (ordered)
            {
                const bool after = pass.mPhase == Clockwork::DrawPhase::AfterResolve;
                const LayerRound round = !after ? LayerRound::None : waterBin ? LayerRound::Near : LayerRound::All;
                appendBlends(after ? Part::Rest : Part::All, round);
                return;
            }
            for (std::size_t i = first; i < last; ++i)
                for (const Id bucket : bins[i]->mBuckets)
                    appendBucket(bucket);
        };
        std::size_t next = 0;
        while (next < bins.size() && binGroup(bins[next]->mKey.mNested, bins[next]->mKey.mNumber) < 2)
        {
            const std::size_t first = next++;
            while (next < bins.size() && bins[next]->mKey.mNumber == bins[first]->mKey.mNumber
                && bins[next]->mKey.mNested == bins[first]->mKey.mNested)
                ++next;
            appendBin(first, next);
        }
        if (pass.mSkyOnly)
            return;
        if (pass.mPhase == Clockwork::DrawPhase::All || pass.mPhase == Clockwork::DrawPhase::BeforeResolve)
            for (const Dispatcher& dispatcher : mDispatchers)
                if (dispatcher.mKey.mMode == osg::StateSet::INHERIT_RENDERBIN_DETAILS)
                    for (const Id bucket : dispatcher.mBuckets)
                        appendBucket(bucket);
        // The composite goes where the last layered bin ends.
        std::size_t cut = std::numeric_limits<std::size_t>::max();
        while (next < bins.size())
        {
            const std::size_t first = next++;
            while (next < bins.size() && bins[next]->mKey.mNumber == bins[first]->mKey.mNumber
                && bins[next]->mKey.mNested == bins[first]->mKey.mNested)
                ++next;
            appendBin(first, next);
            if (layered)
                cut = ranges.size();
        }
        const bool composite = cut != std::numeric_limits<std::size_t>::max();
        if (!fronts.empty())
        {
            // Fronts follow the composite; without one they draw plain.
            thread_local std::vector<PreparedRange> merged;
            merged.clear();
            std::size_t front = 0;
            for (std::size_t index = 0; index <= ranges.size(); ++index)
            {
                for (; front < fronts.size()
                     && (composite ? index >= cut && frontAt[front] <= index : frontAt[front] == index);
                     ++front)
                {
                    merged.push_back(fronts[front]);
                    merged.back().mFront = composite;
                }
                if (index < ranges.size())
                    merged.push_back(ranges[index]);
            }
            ranges.swap(merged);
            if (kept != nullptr)
                *kept = composite;
        }
        cut = std::min(cut, ranges.size());
        if (pass.mLayerPart == Clockwork::LayerPart::Before)
            ranges.resize(cut);
        else if (pass.mLayerPart == Clockwork::LayerPart::After)
            ranges.erase(ranges.begin(), ranges.begin() + static_cast<std::ptrdiff_t>(cut));
        if (Clockwork::casting(pass))
            prepareCasting(ranges, pass);
    }

    // The pipeline orders casters, not the bin.
    void GpuScene::prepareCasting(std::vector<PreparedRange>& ranges, const Clockwork::DrawPass& pass) const
    {
        std::size_t kept = 0;
        for (PreparedRange& range : ranges)
        {
            const bool grass = range.mBucket != sInvalid && mBuckets[range.mBucket].mGrass;
            if (!prepareCasting(range, pass, grass))
                continue;
            ranges[kept++] = range;
        }
        ranges.resize(kept);
        // Opaque depth first, grass last, so tests reject early.
        const bool blockers = pass.mSunBlockers;
        const auto order = [&](const PreparedRange& range) {
            const bool grass = range.mBucket != sInvalid && mBuckets[range.mBucket].mGrass;
            const bool late = !blockers && castingRecord(range.mCasting) != 0;
            return std::tuple(late, !blockers && grass, range.mSource, range.mCasting.mFunction, range.mCasting.mBlend,
                range.mCasting.mCullFace);
        };
        std::stable_sort(ranges.begin(), ranges.end(),
            [&](const PreparedRange& left, const PreparedRange& right) { return order(left) < order(right); });
    }

    bool GpuScene::prepareCasting(PreparedRange& range, const Clockwork::DrawPass& pass, bool grass) const
    {
        range.mCasting = castingState(*range.mStateSet);
        if (additive(*range.mStateSet))
            return false;
        if (pass.mWorldFace.has_value() ? !worldCasts(*range.mStateSet) : range.mCasting.mFunction == GL_NEVER)
            return false;
        // Only the passes the bounce samples leave colour.
        const bool colour = (pass.mWorldFace.has_value() || pass.mGiSun) && albedoReady();
        range.mProgram = castingProgram(range.mCasting.mFunction, pass.mSunBlockers, grass, colour);
        if (range.mProgram == nullptr)
            throw Clockwork::PreparationError{};
        return true;
    }

    void GpuScene::prepareDynamic(std::vector<std::vector<DynamicInstance>>& dynamics,
        const std::vector<osg::Vec4f>& depthAxes, unsigned int frame, std::size_t slot, const SealedFrame* sealed,
        std::vector<std::vector<OrderedItem>>& orderedItems)
    {
        CLOCKWORK_SCOPE("clockwork.scene.dynamic");
        struct DrawOrder
        {
            Id mBucket = 0;
            float mDepth = 0.f;
            Id mMesh = 0;
            Id mIndex = 0;
            DrawSource mSource = DrawSource::Dynamic;
            bool mEffect = false;
        };
        Vk& vk = *mVk;
        std::size_t buckets = 0;
        thread_local std::vector<BinOrder> orders;
        thread_local std::vector<int> bins;
        thread_local std::vector<bool> nested;
        thread_local std::vector<bool> captureOrder;
        thread_local std::vector<bool> firstPerson;
        thread_local std::vector<bool> blended;
        thread_local std::vector<FadePhase> fadeKinds;
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            buckets = mBuckets.size();
            orders.resize(buckets);
            bins.resize(buckets);
            nested.resize(buckets);
            captureOrder.resize(buckets);
            firstPerson.resize(buckets);
            blended.resize(buckets);
            fadeKinds.resize(buckets);
            for (std::size_t bucket = 0; bucket < buckets; ++bucket)
            {
                orders[bucket] = mBuckets[bucket].mOrder;
                bins[bucket] = mBuckets[bucket].mBin;
                nested[bucket] = mBuckets[bucket].mNested;
                captureOrder[bucket] = mBuckets[bucket].mCaptureOrder;
                fadeKinds[bucket] = mBuckets[bucket].mFade;
                blended[bucket] = modeOn(*mBuckets[bucket].mStateSet, GL_BLEND, false);
                firstPerson[bucket] = firstPersonBin(bins[bucket], mBuckets[bucket].mStateSet->getBinName());
            }
        }
        bool drawn = false;
        vk.mDynamicBuckets = static_cast<std::uint32_t>(buckets);
        vk.mDynamicRanges.assign(buckets * dynamics.size(), {});
        vk.mMutableRanges.assign(buckets * dynamics.size(), {});
        vk.mDynamicEffects.assign(buckets * dynamics.size(), 0);
        vk.mMutableEffects.assign(buckets * dynamics.size(), 0);
        vk.mDynamicWorld.assign(buckets * dynamics.size(), 0);
        vk.mMutableWorld.assign(buckets * dynamics.size(), 0);
        vk.mDynamicViews.assign(dynamics.size(), {});
        vk.mDynamicSpans.assign(dynamics.size(), {});
        if (vk.mCounting)
            vk.mTally.mViews.assign(dynamics.size(), {});
        vk.mDynamicKinds = {};
        vk.mDynamicProducers = {};
        vk.mDynamicSets.fill(VK_NULL_HANDLE);
        mDynamicCount.store(0, std::memory_order_relaxed);
        mDynamicCommands.store(0, std::memory_order_relaxed);

        thread_local std::vector<GpuInstance> instances;
        thread_local std::vector<GpuCommand> commands;
        thread_local std::vector<DrawOrder> order;
        instances.clear();
        commands.clear();
        for (Vk::Receiver& receiver : vk.mReceivers)
        {
            receiver.mBounds.init();
            receiver.mRanges.clear();
            receiver.mBox = {};
        }
        std::size_t receiverCount = 0;
        struct ReceiverCommand
        {
            GpuCommand mCommand;
            Id mBucket;
            DrawSource mSource;
            std::uint32_t mReceiver;
        };
        thread_local std::vector<ReceiverCommand> receivers;
        receivers.clear();
        const osg::Geometry* const waterSurface = mWaterSurface.load(std::memory_order_relaxed);

        assert(slot < vk.mMutableVertices.size());
        vk.mMutableSlot = slot;
        if (sealed != nullptr && !sealed->mSimulation.empty())
        {
            vk.mDevice.mRing->beginTimestamp("gpu.particle.simulation");
            simulateParticles(sealed->mSimulation);
            vk.mDevice.mRing->endTimestamp();
        }
        bool boundsRecorded = false;
        bool mutableReady = sealed != nullptr && !sealed->mRanges.empty();
        if (mutableReady)
        {
            const std::size_t limit = mTextures->mBudgetBytes / 8;
            // Vertex budgets count vertices at the budget size.
            const std::size_t vertexLimit = limit / SceneUtil::sBudgetVertexBytes * sizeof(GpuVertex);
            Vk::Arena& vertices = vk.mMutableVertices[slot];
            Vk::Arena& indices = vk.mMutableIndices[slot];
            const std::size_t vertexBytes
                = sealed->mVertices.size() + static_cast<std::size_t>(sealed->mParticleCount) * 4 * sizeof(GpuVertex);
            const std::size_t indexBytes
                = (sealed->mIndices.size() + static_cast<std::size_t>(sealed->mParticleCount) * 6)
                * sizeof(std::uint32_t);
            mutableReady = vk.grow(vertices, vertexBytes, vertexLimit) && vk.grow(indices, indexBytes, limit);
            if (mutableReady && sealed->mParticleCount != 0)
            {
                mutableReady = vk.grow(
                    vk.mParticles, static_cast<VkDeviceSize>(sealed->mParticleCount) * sizeof(SceneUtil::ParticleQuad));
                if (mutableReady)
                    vk.upload(vk.mParticles, 0, sealed->mParticles.data(),
                        sealed->mParticles.size() * sizeof(SceneUtil::ParticleQuad));
            }
            if (mutableReady)
            {
                vk.upload(vertices, 0, sealed->mVertices.data(), sealed->mVertices.size());
                vk.upload(indices, 0, sealed->mIndices.data(), sealed->mIndices.size() * sizeof(std::uint32_t));
                if (sealed->mParticleCount != 0)
                {
                    vk.barrier();
                    // The views' barrier also covers the bounds tasks.
                    const bool bounds = streamParticleBounds(sealed->mSimulation, slot);
                    if (!sealed->mParticleViews.empty())
                    {
                        std::vector<SceneUtil::ParticleView> views;
                        views.reserve(sealed->mParticleViews.size());
                        for (const ParticleRender& render : sealed->mParticleViews)
                            views.push_back(render.mView);
                        if (vk.mTally.mMainView < dynamics.size())
                        {
                            const std::size_t indexBase = sealed->mIndices.size();
                            for (const DynamicInstance& instance : dynamics[vk.mTally.mMainView])
                            {
                                if (instance.mKind != GpuKind::Mesh || !vk.layers(instance.mBucket)
                                    || (vk.mLayerable[instance.mBucket] & 7) != 1
                                    || instance.mSnapshot >= sealed->mRanges.size())
                                    continue;
                                const SnapshotRange& range = sealed->mRanges[instance.mSnapshot];
                                if (range.mFirstIndex < indexBase)
                                    continue;
                                const std::size_t first = (range.mFirstIndex - indexBase) / 6;
                                const auto render
                                    = std::lower_bound(sealed->mParticleViews.begin(), sealed->mParticleViews.end(),
                                        first, [](const ParticleRender& candidate, std::size_t value) {
                                            return candidate.mFirst < value;
                                        });
                                if (render != sealed->mParticleViews.end() && render->mFirst == first)
                                    views[render - sealed->mParticleViews.begin()].mNearFirst = 1;
                            }
                        }
                        std::vector<Vk::ParticleTask> tasks(views.size());
                        for (std::size_t index = 0; index < tasks.size(); ++index)
                        {
                            const ParticleRender& render = sealed->mParticleViews[index];
                            const auto count = render.mStorage->mSimulation->getCapacity();
                            tasks[index].mStates = render.mStorage->mAddress;
                            tasks[index].mSlots = render.mStorage->mAddress
                                + static_cast<VkDeviceSize>(count) * sizeof(SceneUtil::ParticleState);
                            tasks[index].mCapacity = count;
                            tasks[index].mQuadBase = render.mFirst;
                            vk.mDevice.mRing->retire([held = render.mStorage] {}, vk.pending());
                        }
                        vk.expandParticleViews(views, tasks);
                    }
                    else if (bounds)
                        vk.barrier();
                    ParticleParams params{ vk.mParticles.mAddress, vertices.mAddress, indices.mAddress,
                        static_cast<std::uint32_t>(sealed->mVertices.size() / sizeof(GpuVertex)),
                        static_cast<std::uint32_t>(sealed->mIndices.size()), 0,
                        static_cast<std::uint32_t>(sealed->mParticleCount * 4) };
                    constexpr std::uint32_t groupSize = 64;
                    constexpr std::uint32_t batchSize = sMaxTaskGroups * groupSize;
                    vk.mDevice.mRing->beginTimestamp("gpu.particles");
                    // Bounds read only the states, so they overlap the expansion.
                    if (bounds)
                        dispatchParticleBounds();
                    while (params.mFirst < params.mCount)
                    {
                        const std::uint32_t count = std::min(batchSize, params.mCount - params.mFirst);
                        if (!vk.dispatch(
                                Vk::StageParticles, &params, sizeof(params), (count + groupSize - 1) / groupSize, 1))
                            throw std::runtime_error("Particle output dispatch failed");
                        params.mFirst += count;
                    }
                    vk.mDevice.mRing->endTimestamp();
                    vk.barrier();
                    if (bounds)
                        copyParticleBounds();
                    boundsRecorded = true;
                }
            }
        }
        if (sealed != nullptr && !boundsRecorded)
            recordParticleBounds(sealed->mSimulation, slot);
        mTextures->mReservedBytes.store(vk.reservedBytes(), std::memory_order_relaxed);

        for (std::size_t viewIndex = 0; viewIndex < dynamics.size(); ++viewIndex)
        {
            const std::vector<DynamicInstance>& dynamic = dynamics[viewIndex];
            if (dynamic.empty())
                continue;
            const bool orderFree = vk.mOrderFree[viewIndex];
            const auto viewFirst = static_cast<std::uint32_t>(instances.size());
            const auto viewCommand = static_cast<std::uint32_t>(commands.size());
            const osg::Vec4f& axis = depthAxes[viewIndex];
            order.clear();
            order.reserve(dynamic.size());
            for (Id i = 0; i < dynamic.size(); ++i)
            {
                const DynamicInstance& instance = dynamic[i];
                // A faded out actor draws nothing, not even depth.
                if (instance.mFadeGroup != 0 && instance.mFade <= 0.f)
                    continue;
                float depth = 0.f;
                // Order-free views and layers group by mesh.
                const bool unsorted = orderFree || (viewIndex == vk.mTally.mMainView && vk.layers(instance.mBucket));
                if (instance.mBucket < orders.size() && orders[instance.mBucket] == BinOrder::Depth && !unsorted)
                {
                    const osg::Vec3f& centre = instance.mCenter;
                    depth = -(centre.x() * axis.x() + centre.y() * axis.y() + centre.z() * axis.z() + axis.w());
                    if (!std::isfinite(depth))
                        continue;
                }
                const DrawSource source = instance.mKind == GpuKind::Mesh ? DrawSource::Mutable : DrawSource::Dynamic;
                if (source == DrawSource::Mutable && (!mutableReady || instance.mSnapshot >= sealed->mRanges.size()))
                    continue;
                order.push_back(DrawOrder{ instance.mBucket, depth,
                    source == DrawSource::Mutable ? instance.mSnapshot : instance.mMesh, i, source, instance.mEffect });
            }
            std::sort(order.begin(), order.end(), [orderFree](const DrawOrder& left, const DrawOrder& right) {
                if (left.mBucket != right.mBucket)
                    return left.mBucket < right.mBucket;
                if (left.mSource != right.mSource)
                    return left.mSource < right.mSource;
                if (left.mDepth != right.mDepth)
                    return left.mDepth > right.mDepth;
                if (left.mEffect != right.mEffect)
                    return right.mEffect;
                const bool cullOrder = !orderFree && left.mBucket < captureOrder.size() && captureOrder[left.mBucket];
                if (left.mMesh != right.mMesh && !cullOrder)
                    return left.mMesh < right.mMesh;
                return left.mIndex < right.mIndex;
            });

            const std::uint32_t poseCount = sealed != nullptr ? sealed->mPoses.mCount : 0;

            std::size_t first = 0;
            while (first < order.size())
            {
                const DynamicInstance& head = dynamic[order[first].mIndex];
                std::size_t last = first + 1;
                while (last < order.size() && order[last].mBucket == head.mBucket
                    && order[last].mSource == order[first].mSource && order[last].mMesh == order[first].mMesh
                    && order[last].mEffect == order[first].mEffect)
                    ++last;

                Mesh mesh;
                {
                    const std::lock_guard<std::mutex> lock(mMutex);
                    if (head.mMesh >= mMeshes.size() || !mMeshes[head.mMesh].mGeometry.valid()
                        || mMeshes[head.mMesh].mFailed)
                    {
                        first = last;
                        continue;
                    }
                    mesh = mMeshes[head.mMesh];
                }
                const DrawSource source = order[first].mSource;
                const SnapshotRange* snapshot
                    = source == DrawSource::Mutable ? &sealed->mRanges[order[first].mMesh] : nullptr;

                // Templates read their topology at its arena offset.
                const std::uint32_t topology = head.mBatch != nullptr ? head.mBatch->mTopology->mFirst : 0;
                if (topology == sInvalid)
                {
                    first = last;
                    continue;
                }
                const auto baseInstance = static_cast<std::uint32_t>(instances.size());
                bool world = false;
                // The main view stores its layered buckets unsorted.
                const bool ordered = head.mBucket < orders.size() && orders[head.mBucket] != BinOrder::State
                    && !orderFree && !(viewIndex == vk.mTally.mMainView && vk.layers(head.mBucket));
                const bool surface = waterSurface != nullptr && mesh.mKey == waterSurface;
                for (std::size_t i = first; i < last; ++i)
                {
                    const DynamicInstance& instance = dynamic[order[i].mIndex];
                    // The slot may hold a newer mesh.
                    if (instance.mGeneration != mesh.mGeneration)
                        continue;
                    GpuInstance record{};
                    for (int row = 0; row < 3; ++row)
                        for (int col = 0; col < 4; ++col)
                            record.mRows[row][col] = instance.mWorld(col, row);
                    record.mMaterial[0] = instance.mMaterial;
                    // Dither twins read it; one means no discard.
                    std::memcpy(&record.mMaterial[1], &instance.mFade, sizeof(float));
                    if (instance.mProducer == GpuProducer::Actor)
                        record.mMeta[0] = sFlagActor << 24;
                    // Effect particles take local shadows per corner.
                    if (instance.mEffect)
                        record.mMeta[0] |= sFlagEffect << 24;
                    if (instance.mPose.mCount != 0)
                    {
                        const SkinPose& pose = instance.mPose;
                        if (pose.mFrame != frame || std::size_t{ pose.mFirst } + pose.mCount > poseCount)
                            continue;
                        // Zero means no pose.
                        record.mMaterial[2] = pose.mFirst + 1;
                        record.mMaterial[3] = topology;
                    }
                    if (viewIndex == vk.mTally.mMainView && instance.mReceiver != 0
                        && vk.mBounce.mImage != VK_NULL_HANDLE && (blended[head.mBucket] || instance.mFadeGroup != 0))
                    {
                        record.mMeta[3] = instance.mReceiver;
                        receiverCount = std::max<std::size_t>(receiverCount, instance.mReceiver);
                        vk.mReceivers.resize(std::max<std::size_t>(vk.mReceivers.size(), instance.mReceiver));
                        Vk::Receiver& receiver = vk.mReceivers[instance.mReceiver - 1];
                        const osg::Vec3f radius(instance.mRadius, instance.mRadius, instance.mRadius);
                        receiver.mBounds.expandBy(instance.mCenter - radius);
                        receiver.mBounds.expandBy(instance.mCenter + radius);
                        receivers.push_back(
                            { GpuCommand{ snapshot != nullptr ? snapshot->mIndexCount : mesh.mIndexCount, 1,
                                  snapshot != nullptr ? snapshot->mFirstIndex : mesh.mFirstIndex,
                                  snapshot != nullptr ? static_cast<std::int32_t>(snapshot->mFirstVertex)
                                                      : mesh.mBaseVertex,
                                  static_cast<std::uint32_t>(instances.size()) },
                                head.mBucket, source, instance.mReceiver });
                    }
                    instances.push_back(record);
                    world = world || instance.mProducer != GpuProducer::Actor;
                    if (ordered)
                    {
                        const auto command = static_cast<std::uint32_t>(commands.size());
                        commands.push_back(GpuCommand{ snapshot != nullptr ? snapshot->mIndexCount : mesh.mIndexCount,
                            1, snapshot != nullptr ? snapshot->mFirstIndex : mesh.mFirstIndex,
                            snapshot != nullptr ? static_cast<std::int32_t>(snapshot->mFirstVertex) : mesh.mBaseVertex,
                            static_cast<std::uint32_t>(instances.size() - 1) });
                        const FadePhase fade = instance.mFadeGroup != 0 ? fadeKinds[head.mBucket] : FadePhase::None;
                        const auto push = [&](FadePhase phase) {
                            // An actor's parts stay together, depth first.
                            const std::uint64_t identity = phase == FadePhase::None
                                ? instance.mOrder << 32
                                : std::uint64_t{ instance.mFadeGroup } << 40
                                    | std::uint64_t{ static_cast<std::uint8_t>(phase) } << 32
                                    | static_cast<std::uint32_t>(instance.mOrder);
                            // The surface's span is its height.
                            const float reach = surface ? 0.f : instance.mRadius;
                            orderedItems[viewIndex].push_back(OrderedItem{ head.mBucket,
                                static_cast<Id>(instances.size() - 1), static_cast<std::uint32_t>(viewIndex), command,
                                order[i].mDepth, identity, source, orders[head.mBucket], bins[head.mBucket],
                                nested[head.mBucket], phase, instance.mCenter.z() - reach, instance.mCenter.z() + reach,
                                surface ? WaterSide::Surface : WaterSide::Near });
                            orderedItems[viewIndex].back().mLocalSlots = instance.mLocalSlots;
                            orderedItems[viewIndex].back().mEffect = instance.mEffect;
                        };
                        if (fade == FadePhase::Layer)
                        {
                            push(FadePhase::Depth);
                            push(FadePhase::Opacity);
                        }
                        else if (fade == FadePhase::Blended)
                            push(FadePhase::Cover);
                        push(fade);
                    }
                    ++vk.mDynamicKinds[static_cast<std::size_t>(instance.mKind)];
                    ++vk.mDynamicProducers[static_cast<std::size_t>(instance.mProducer)];
                }

                if (instances.size() == baseInstance)
                {
                    first = last;
                    continue;
                }
                if (vk.mCounting)
                {
                    const std::uint64_t count = instances.size() - baseInstance;
                    Vk::ViewTally& tally = vk.mTally.mViews[viewIndex];
                    tally.mVertices += count * (snapshot != nullptr ? snapshot->mVertexCount : mesh.mVertexCount);
                    tally.mIndices += count * (snapshot != nullptr ? snapshot->mIndexCount : mesh.mIndexCount);
                    tally.mOrdered += ordered ? static_cast<std::uint32_t>(count) : 0;
                }
                drawn = drawn || firstPerson[head.mBucket];
                if (!ordered && head.mBucket < buckets)
                {
                    auto& ranges = source == DrawSource::Mutable ? vk.mMutableRanges : vk.mDynamicRanges;
                    auto& range = ranges[viewIndex * buckets + head.mBucket];
                    if (range.second == 0)
                        range.first = static_cast<std::uint32_t>(commands.size());
                    ++range.second;
                    // Effect commands sort last within their range.
                    auto& effects = source == DrawSource::Mutable ? vk.mMutableEffects : vk.mDynamicEffects;
                    if (head.mEffect)
                        ++effects[viewIndex * buckets + head.mBucket];
                    auto& worlds = source == DrawSource::Mutable ? vk.mMutableWorld : vk.mDynamicWorld;
                    if (world)
                        ++worlds[viewIndex * buckets + head.mBucket];
                }
                if (!ordered)
                    commands.push_back(GpuCommand{ snapshot != nullptr ? snapshot->mIndexCount : mesh.mIndexCount,
                        static_cast<std::uint32_t>(instances.size()) - baseInstance,
                        snapshot != nullptr ? snapshot->mFirstIndex : mesh.mFirstIndex,
                        snapshot != nullptr ? static_cast<std::int32_t>(snapshot->mFirstVertex) : mesh.mBaseVertex,
                        baseInstance });
                first = last;
            }
            vk.mDynamicViews[viewIndex] = { static_cast<std::uint32_t>(instances.size()) - viewFirst,
                static_cast<std::uint32_t>(commands.size()) - viewCommand };
            vk.mDynamicSpans[viewIndex] = { viewCommand, vk.mDynamicViews[viewIndex].second };
            if (vk.mCounting)
            {
                vk.mTally.mViews[viewIndex].mDynamic = vk.mDynamicViews[viewIndex].first;
                vk.mTally.mViews[viewIndex].mDynamicCommands = vk.mDynamicViews[viewIndex].second;
            }
        }
        mFirstPersonDrawn.store(drawn, std::memory_order_relaxed);
        if (vk.mTablesFrame)
            vk.stageDraws(dynamics, instances, std::as_bytes(std::span(commands)), orderedItems);

        for (const ReceiverCommand& receiver : receivers)
        {
            const Bucket& bucket = mBuckets[receiver.mBucket];
            vk.mReceivers[receiver.mReceiver - 1].mRanges.push_back(
                PreparedRange{ bucket.mStateSet.get(), bucket.mProgram.get(), receiver.mBucket,
                    static_cast<std::uint32_t>(commands.size()), 1, receiver.mSource, {} });
            commands.push_back(receiver.mCommand);
        }
        vk.mReceivers.resize(receiverCount);
        vk.prepareReceivers();
        if (instances.empty())
            return;
        thread_local std::vector<std::uint32_t> visible;
        visible.resize(instances.size());
        std::iota(visible.begin(), visible.end(), 0u);

        bool streamed = vk.stream(vk.mDynamicInstance, instances.data(), instances.size() * sizeof(GpuInstance)) != 0;
        streamed
            = vk.stream(vk.mDynamicVisible, visible.data(), visible.size() * sizeof(std::uint32_t)) != 0 && streamed;
        streamed
            = vk.stream(vk.mDynamicCommand, commands.data(), commands.size() * sizeof(GpuCommand)) != 0 && streamed;
        if (!streamed)
        {
            // Logged once a frame at most.
            Log(Debug::Warning) << "GPU dynamic buffers exceed the budget";
            vk.mTally.mViews.assign(vk.mTally.mViews.size(), {});
            vk.mDynamicRanges.assign(vk.mDynamicRanges.size(), {});
            vk.mMutableRanges.assign(vk.mMutableRanges.size(), {});
            vk.mDynamicEffects.assign(vk.mDynamicEffects.size(), 0);
            vk.mMutableEffects.assign(vk.mMutableEffects.size(), 0);
            vk.mDynamicWorld.assign(vk.mDynamicWorld.size(), 0);
            vk.mMutableWorld.assign(vk.mMutableWorld.size(), 0);
            vk.mDynamicSpans.clear();
            vk.mReceivers.clear();
            for (std::vector<OrderedItem>& items : orderedItems)
                std::erase_if(items, [](const OrderedItem& item) { return item.mSource != DrawSource::Static; });
            return;
        }

        mDynamicCount.store(instances.size(), std::memory_order_relaxed);
        mDynamicCommands.store(commands.size(), std::memory_order_relaxed);
    }

    void GpuScene::Vk::prepareReceivers()
    {
        if (mReceivers.empty())
            return;
        using Word = std::array<std::uint32_t, 4>;
        const VkDeviceSize limit = std::min<VkDeviceSize>(mStorageLimit / sizeof(Word), 0xffffffffu);
        const VkDeviceSize headerWords = (VkDeviceSize{ mReceivers.size() } + 1) * 2;
        if (mReceivers.size() > 0xffffffu || headerWords > limit)
            throw Clockwork::PreparationError{};
        thread_local std::vector<Word> header;
        header.assign(static_cast<std::size_t>(headerWords), {});
        VkDeviceSize offset = headerWords;
        const int width = static_cast<int>(mBounce.mWidth);
        const int height = static_cast<int>(mBounce.mHeight / 2);
        for (std::size_t index = 0; index < mReceivers.size(); ++index)
        {
            Receiver& receiver = mReceivers[index];
            if (!receiver.mBounds.valid())
                continue;
            osg::Vec2d low(1.0, 1.0);
            osg::Vec2d high(-1.0, -1.0);
            bool crossing = false;
            for (unsigned int corner = 0; corner < 8; ++corner)
            {
                const osg::Vec4d clip = osg::Vec4d(receiver.mBounds.corner(corner), 1.0) * mReceiverSpace;
                crossing = crossing || clip.w() <= 0.0;
                if (clip.w() <= 0.0)
                    continue;
                for (int axis = 0; axis < 2; ++axis)
                {
                    low[axis] = std::min(low[axis], clip[axis] / clip.w());
                    high[axis] = std::max(high[axis], clip[axis] / clip.w());
                }
            }
            for (int axis = 0; axis < 2; ++axis)
            {
                low[axis] = std::clamp(low[axis], -1.0, 1.0);
                high[axis] = std::clamp(high[axis], -1.0, 1.0);
            }
            const int left
                = crossing ? 0 : std::clamp(static_cast<int>(std::floor((low.x() + 1.0) * width * 0.5)) - 1, 0, width);
            const int right = crossing
                ? width
                : std::clamp(static_cast<int>(std::ceil((high.x() + 1.0) * width * 0.5)) + 1, 0, width);
            const int top = crossing
                ? 0
                : std::clamp(static_cast<int>(std::floor((1.0 - high.y()) * height * 0.5)) - 1, 0, height);
            const int bottom = crossing
                ? height
                : std::clamp(static_cast<int>(std::ceil((1.0 - low.y()) * height * 0.5)) + 1, 0, height);
            receiver.mBox = { static_cast<std::uint32_t>(left), static_cast<std::uint32_t>(top),
                static_cast<std::uint32_t>(std::max(right - left, 0)),
                static_cast<std::uint32_t>(std::max(bottom - top, 0)) };
            const VkDeviceSize texels = VkDeviceSize{ receiver.mBox[2] } * receiver.mBox[3] * 2;
            if (texels > limit - offset)
                throw Clockwork::PreparationError{};
            header[(index + 1) * 2] = receiver.mBox;
            header[(index + 1) * 2 + 1][0] = static_cast<std::uint32_t>(offset);
            offset += texels;
        }
        if (!grow(mActorBounce, offset * sizeof(Word), 0, false))
            throw Clockwork::PreparationError{};
        upload(mActorBounce, 0, header.data(), header.size() * sizeof(Word));
        barrier();
    }

    void GpuScene::buildActorBounce(
        const Clockwork::DrawPass& main, const Vulkan::ImageHandle& depth, const Vulkan::ImageHandle* colour)
    {
        Vk& vk = *mVk;
        if (vk.mReceivers.empty())
            return;
        vk.mDevice.mRing->beginTimestamp("gpu.actor");
        Clockwork::DrawPass pass = main;
        pass.mPhase = Clockwork::DrawPhase::Prepass;
        pass.mDepthFormat = depth.mFormat;
        pass.mNormalsFormat = VK_FORMAT_UNDEFINED;
        pass.mOpaqueDepth = VK_NULL_HANDLE;
        pass.mOpaqueColour = VK_NULL_HANDLE;
        for (std::size_t index = 0; index < vk.mReceivers.size(); ++index)
        {
            const Vk::Receiver& receiver = vk.mReceivers[index];
            if (receiver.mBox[2] == 0 || receiver.mBox[3] == 0)
                continue;
            pass.mReceiver = static_cast<std::uint32_t>(index + 1);
            const bool drawn = Clockwork::drawPrepass(vk.mDevice.mDevice->commands(), vk.mDevice.mRing->commands(),
                *this, depth, { depth.mWidth, depth.mHeight }, pass, true, colour);
            if (drawn)
                buildBounce(depth, pass.mCamera->getProjectionMatrix(), std::nullopt, pass.mReceiver);
        }
        vk.mDevice.mRing->endTimestamp();
    }

    void GpuScene::setWorldShadows(const Clockwork::WorldShadowState& state)
    {
        if (mVk == nullptr)
            return;
        mVk->mWorldAtlas = state.mAtlas;
        mVk->mWorldFine = state.mFine;
        mVk->mWorldWanted = state.mWanted;
        mVk->resizeWorldRooms(state.mLayers, state.mFineLayers);
    }

    void GpuScene::setSunCascades(const Clockwork::SunCascadeState& state)
    {
        if (mVk == nullptr)
            return;
        mVk->mCascadeDepth = state.mDepth;
        mVk->mCascadeBlockers = state.mBlockers;
        mVk->mBlockerColour = state.mBlockerColour;
        mVk->mFarDepth = state.mFar;
        mVk->mFarPrevious = state.mFarPrevious;
        mVk->mCascadeDistance = state.mDistance;
        mVk->mCascadeNormalOffset = state.mNormalOffset;
        mVk->mCascadeSoftness = state.mSoftness;
        mVk->mSunBounce = state.mBounce;
        mVk->mGiSun = state.mGiSun;
        mVk->mGiSpace = state.mGiSpace;
        mVk->mGiToSun = state.mGiToSun;
        mVk->mGiAlbedoHalf = state.mGiAlbedoHalf;
        mVk->mGiEyeRays = state.mGiEyeRays;
        mVk->mGiOld = state.mGiOld;
        mVk->mGiOldSpace = state.mGiOldSpace;
        mVk->mGiOldToSun = state.mGiOldToSun;
        mVk->mGiOldEyeRays = state.mGiOldEyeRays;
        mVk->mGiShare = state.mGiShare;
    }

    void GpuScene::setActorOcclusion(std::span<const SceneUtil::ActorCapsule> capsules)
    {
        if (mVk == nullptr)
            return;
        mVk->mCapsules.assign(capsules.begin(), capsules.end());
    }

    void GpuScene::setRipples(const Clockwork::RippleStep* step)
    {
        if (mVk == nullptr)
            return;
        mVk->mRippleWanted = step != nullptr;
        if (step != nullptr)
            mVk->mRippleStep = *step;
    }

    void GpuScene::setLocalShadows(const Clockwork::LocalShadowState& state)
    {
        if (mVk == nullptr)
            return;
        mVk->mLocalAtlas = state.mAtlas;
        mVk->mLocalCaster = state.mCaster;
        mVk->mLocalFloor = state.mFloorMargin;
        mVk->mLocalPlanes.clear();
        mVk->mLocalReceivers.clear();
        const std::size_t live = std::min<std::size_t>(std::max(state.mCount, 0), state.mSlots.size());
        for (const SceneUtil::LocalShadowManager::SlotData& slot : std::span(state.mSlots).first(live))
        {
            if (slot.mWeight.x() != 0.f)
                mVk->mLocalReceivers.emplace_back(slot.mAnchor.x(), slot.mAnchor.y(), slot.mAnchor.w());
            const auto planes = SceneUtil::slotPlanes(slot, state.mNormalOffset);
            mVk->mLocalPlanes.insert(mVk->mLocalPlanes.end(), planes.begin(), planes.end());
        }
        mVk->uploadSlots(std::span(state.mSlots));
    }

    std::uint16_t GpuScene::Vk::layerKind(GpuScene& scene, const Bucket& bucket, bool* sorted)
    {
        if (bucket.mOrder != BinOrder::Depth || bucket.mProgram == nullptr)
            return 0;
        const osg::StateSet& state = *bucket.mStateSet;
        const std::string& name = state.getBinName();
        // The main pass's sorted bins after the opaque copy.
        const int group = binGroup(bucket.mNested, bucket.mBin);
        if (group < 3 || (group == 3 && bucket.mBin < MWRender::RenderBin_OpaqueResolve) || name == "Distortion"
            || firstPersonBin(bucket.mBin, name) || (bucket.mFade == FadePhase::None && GpuScene::fades(state))
            || GpuScene::dithers(state))
            return 0;
        static const Shader::SpirvProgram sNone;
        const Clockwork::PipelineKey key
            = Clockwork::pipelineKey(state, sNone, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_D32_SFLOAT);
        constexpr std::uint32_t colour = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
        if (!key.mBlend || key.mBlendOp != VK_BLEND_OP_ADD || (key.mColourMask & colour) != colour || !key.mDepthTest
            || key.mStencil || (key.mAlphaToCoverage && bucket.mFade == FadePhase::None)
            || (key.mDepthCompare != VK_COMPARE_OP_GREATER_OR_EQUAL && key.mDepthCompare != VK_COMPARE_OP_GREATER))
            return 0;
        std::uint16_t kind = 0;
        if (key.mSourceFactor == VK_BLEND_FACTOR_SRC_ALPHA
            && key.mDestinationFactor == VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA)
            kind = 1;
        else if (key.mSourceFactor == VK_BLEND_FACTOR_SRC_ALPHA && key.mDestinationFactor == VK_BLEND_FACTOR_ONE)
            kind = 2;
        else if (key.mSourceFactor == VK_BLEND_FACTOR_ONE && key.mDestinationFactor == VK_BLEND_FACTOR_ONE)
            kind = 3;
        // A multiply's slot scales farther layers; fading actors stay ordered.
        else if (bucket.mFade == FadePhase::None
            && ((key.mSourceFactor == VK_BLEND_FACTOR_ZERO && key.mDestinationFactor == VK_BLEND_FACTOR_SRC_COLOR)
                || (key.mSourceFactor == VK_BLEND_FACTOR_DST_COLOR && key.mDestinationFactor == VK_BLEND_FACTOR_ZERO)))
            kind = 4;
        // Depth-writing blends draw in sorted order, as OpenGL does.
        if (kind != 0 && key.mDepthWrite && bucket.mFade == FadePhase::None)
        {
            if (sorted != nullptr)
                *sorted = true;
            return 0;
        }
        // Only the objects template stores layers.
        const std::shared_ptr<const Shader::SpirvProgram> base = kind != 0 ? twin(scene, *bucket.mProgram) : nullptr;
        if (base == nullptr || base->mTemplate != "compatibility/objects")
            return 0;
        // Stored particles cost most; they blend after the composite.
        const auto particle = base->mDefines.find("particle");
        // Front reads need early tests, which depth writes forbid.
        if (kind <= 3 && !key.mDepthWrite && particle != base->mDefines.end() && particle->second == "1")
        {
            const Vulkan::VulkanCaps& caps = mDevice.mDevice->caps();
            // Later entries demote on discard; 1.2 needs the extension.
            const bool demote = caps.mEntry == Vulkan::Entry::Vulkan12 && caps.mHelperDemote;
            return kind | sLayerFront | (caps.mPostDepthCoverage ? 256 : 0) | (demote ? sLayerDemote : 0);
        }
        const bool interlock = mLayerInterlock && mDevice.mDevice->caps().mPixelInterlock;
        if (mDevice.mDevice->caps().mPostDepthCoverage)
            kind |= 256;
        else if (mDevice.mDevice->caps().mSampleRateShading)
            kind |= 64;
        // The composite writes the depth such a surface wrote.
        if (key.mDepthWrite && bucket.mFade != FadePhase::Layer)
            kind |= 8;
        // Actor layers retain their ordered depth phases.
        if (bucket.mFade != FadePhase::None)
            kind |= 16;
        if (interlock)
            kind |= 128;
        return kind;
    }

    GpuScene::Vk::RangeVerdict GpuScene::Vk::rangeKey(GpuScene& scene, const Clockwork::DrawPass& pass,
        const PreparedRange& range, const osg::Program* depthProgram, bool prepassed, std::uint16_t layer,
        RangeKey& out)
    {
        out = {};
        const auto* face
            = static_cast<const osg::FrontFace*>(range.mStateSet->getAttribute(osg::StateAttribute::FRONTFACE));
        out.mClockwise = pass.mMirrored != (face != nullptr && face->getMode() == osg::FrontFace::CLOCKWISE);
        const bool clip = pass.mMirrored || pass.mClipPlane != osg::Vec4f{};
        const bool casting = Clockwork::casting(pass);
        const bool prepass
            = pass.mPhase == Clockwork::DrawPhase::Prepass || pass.mPhase == Clockwork::DrawPhase::PrepassSeed;
        const bool transparentDepth = pass.mPhase == Clockwork::DrawPhase::TransparentDepth;
        const bool distortion = pass.mPhase == Clockwork::DrawPhase::Distortion;
        // Only colour passes under the scene root inherit it.
        const bool wireframe = pass.mScene.mWireframe && !pass.mPrecipitation;
        if (transparentDepth)
        {
            // As the classic post-pass: no particles and no water.
            const std::size_t waits = mTwinWaits;
            const std::shared_ptr<const Shader::SpirvProgram> own = twin(scene, *range.mProgram);
            // A compiling twin cannot tell particles yet.
            if (mTwinWaits != waits)
                return RangeVerdict::NoTwin;
            if (own != nullptr)
            {
                // Mutable meshes include morphing heads; only particles stay out.
                const auto particle = own->mDefines.find("particle");
                if (own->mTemplate == "compatibility/water"
                    || (particle != own->mDefines.end() && particle->second == "1"))
                    return RangeVerdict::Skip;
            }
            // Its depth phase already wrote this.
            if (range.mFade == FadePhase::Layer)
                return RangeVerdict::Skip;
        }
        // Alpha passes serve only a blended body's colour.
        const bool alphaPass = range.mFade == FadePhase::Opacity || range.mFade == FadePhase::Cover;
        if (alphaPass
            && (transparentDepth || depthProgram != nullptr || casting || prepass || distortion
                || pass.mReflectionProbe))
            return RangeVerdict::Skip;
        if (range.mLayer != LayerRound::None)
        {
            std::uint16_t kind = layer;
            if (pass.mSamples == VK_SAMPLE_COUNT_1_BIT)
                kind &= ~64;
            out.mProgram = twin(scene, *range.mProgram, false, false, false, false, range.mFade, kind, false, clip);
            if (out.mProgram == nullptr)
                return RangeVerdict::NoTwin;
            out.mKey = Clockwork::layerKey(
                *range.mStateSet, *out.mProgram, pass.mColourFormat, pass.mDepthFormat, (kind & 7) == 4);
            out.mKey.mNormalsFormat = pass.mNormalsFormat;
            out.mKey.mDynamicFrontFace = mDevice.mDevice->caps().mDynamicFrontFace;
            out.mKey.mDynamicTests = out.mKey.mDynamicFrontFace;
            if (!out.mKey.mDynamicFrontFace)
                out.mKey.mClockwise = out.mClockwise;
            out.mKey.mSamples = pass.mSamples;
            out.mKey.mLocalSlots = pass.mLocalCount != 0 && range.mLocalSlots;
            out.mKey.mLocalWorld = range.mLocalWorld;
            out.mKey.mParticleCorners = range.mEffect;
            out.mKey.mPolygonLine = wireframe && !fills(*range.mStateSet);
            if (out.mKey.mPolygonLine && !mDevice.mDevice->caps().mFillModeNonSolid)
                return RangeVerdict::Skip;
            if (range.mFade == FadePhase::Layer)
            {
                out.mKey.mDepthCompare = out.mKey.mPolygonLine ? VK_COMPARE_OP_GREATER_OR_EQUAL : VK_COMPARE_OP_EQUAL;
                if (out.mKey.mPolygonLine)
                {
                    out.mKey.mOffsetFactor = (out.mKey.mOffset ? out.mKey.mOffsetFactor : 0.f) + 1.f;
                    out.mKey.mOffsetUnits = (out.mKey.mOffset ? out.mKey.mOffsetUnits : 0.f) + 1.f;
                    out.mKey.mOffset = true;
                }
            }
            return RangeVerdict::Draw;
        }
        const osg::Program* const source = depthProgram != nullptr ? depthProgram : range.mProgram;
        // Without samples a coverage twin must discard.
        const bool plainAlpha = pass.mSamples == VK_SAMPLE_COUNT_1_BIT && !casting && depthProgram == nullptr
            && Clockwork::alphaToCoverage(*range.mStateSet);
        const bool dither = depthProgram == nullptr && dithers(*range.mStateSet);
        const bool fadeDepth = depthProgram == nullptr && range.mFade == FadePhase::Depth;
        const bool fadeColour = depthProgram == nullptr
            && (range.mFade == FadePhase::Layer || range.mFade == FadePhase::Blended || alphaPass);
        // Crossing depth must retain the colour draw's water side.
        const bool waterSide = depthProgram == nullptr && !casting && !prepass && !distortion
            && (!fadeDepth || range.mWaterSide != 0) && range.mStateSet->getBinName() == "DepthSortedBin";
        // The opacity pass shares the body's colour program.
        const FadePhase fadeProgram = range.mFade == FadePhase::Opacity ? FadePhase::Layer : range.mFade;
        // Only the main view's last colour round reads kept layers.
        const bool front = range.mFront && (layer & sLayerFront) != 0 && depthProgram == nullptr && !casting && !prepass
            && !distortion && !pass.mReflectionProbe;
        out.mProgram = twin(scene, *source, prepass || fadeDepth, distortion, plainAlpha, dither,
            fadeColour ? fadeProgram : FadePhase::None,
            front ? static_cast<std::uint16_t>(layer & (sLayerFront | sLayerDemote | 256 | 7)) : 0, waterSide, clip,
            range.mStream != sInvalid);
        if (out.mProgram == nullptr)
            return RangeVerdict::NoTwin;
        const Shader::SpirvProgram& program = *out.mProgram;
        Clockwork::PipelineKey& key = out.mKey;
        if (casting)
        {
            key = Clockwork::castingKey(*range.mStateSet, program, pass.mDepthFormat, pass.mCasting);
            // Blocker shaders discard back faces; skip rasterizing them.
            if (pass.mSunBlockers || (pass.mShadowSlot.has_value() && pass.mShadowPass == 1))
                key.mCullMode = VK_CULL_MODE_BACK_BIT;
            // Colour blockers test the casters and keep the nearest.
            if (pass.mSunBlockers && pass.mColourFormat != VK_FORMAT_UNDEFINED)
            {
                key.mColourFormat = pass.mColourFormat;
                key.mColourMask = VK_COLOR_COMPONENT_R_BIT;
                key.mBlend = true;
                key.mSourceFactor = VK_BLEND_FACTOR_ONE;
                key.mDestinationFactor = VK_BLEND_FACTOR_ONE;
                key.mBlendOp = VK_BLEND_OP_MIN;
                key.mDepthWrite = false;
                key.mDepthCompare = VK_COMPARE_OP_GREATER;
            }
            // Steady opaque casters never discard: depth alone suffices.
            const auto dithered = program.mDefines.find("ditherFade");
            const bool steady = range.mSource == DrawSource::Static
                ? range.mSplit == FadeSplit::Steady
                : range.mSource == DrawSource::Dynamic && range.mFade == FadePhase::None && !range.mEffect;
            if (pass.mShadowMap.has_value() && !pass.mSunBlockers && steady && castingRecord(range.mCasting) == 0
                && (dithered == program.mDefines.end() || dithered->second != "1"))
            {
                key.mFragment = 0;
                key.mDepthOnly = true;
            }
        }
        else if (prepass)
        {
            key = Clockwork::prepassKey(*range.mStateSet, program, pass.mDepthFormat);
            key.mColourFormat = pass.mColourFormat;
            if (pass.mColourFormat != VK_FORMAT_UNDEFINED)
                key.mColourMask = 0;
            key.mSlotSurface = pass.mSlotSurface;
            // These shaders write it; the others leave it clear.
            key.mSlotWrite = pass.mSlotSurface && !pass.mSlotIdle
                && (key.mDepthOnly || program.mTemplate == "compatibility/objects"
                    || program.mTemplate == "compatibility/groundcover");
        }
        else if (transparentDepth)
            key = Clockwork::postDepthKey(*range.mStateSet, program, pass.mDepthFormat);
        else if (fadeDepth)
        {
            // The prepass's state in this pass's attachments.
            key = Clockwork::prepassKey(*range.mStateSet, program, pass.mDepthFormat);
            key.mColourFormat = pass.mColourFormat;
            key.mColourMask = 0;
            key.mNormalsFormat = pass.mNormalsFormat;
            key.mNormalsWrite = false;
            key.mDepthTest = true;
            key.mDepthWrite = true;
            key.mDepthCompare = VK_COMPARE_OP_GREATER_OR_EQUAL;
        }
        else
        {
            key = Clockwork::pipelineKey(*range.mStateSet, program, pass.mColourFormat, pass.mDepthFormat);
            key.mNormalsFormat = pass.mNormalsFormat;
            // Classic hangs the water under the root node.
            key.mPolygonLine = wireframe && program.mTemplate != "compatibility/water" && !fills(*range.mStateSet);
            if (key.mPolygonLine && !mDevice.mDevice->caps().mFillModeNonSolid)
            {
                if (!mLineWarned)
                    Log(Debug::Warning) << "This device draws no wireframe";
                mLineWarned = true;
                return RangeVerdict::Skip;
            }
        }
        // The main pass must accept this depth.
        if (prepass && (!key.mDepthWrite || !key.mDepthTest || key.mDepthCompare != VK_COMPARE_OP_GREATER_OR_EQUAL))
            return RangeVerdict::Skip;
        key.mSkinning = range.mSource != DrawSource::Static;
        key.mDynamicFrontFace = mDevice.mDevice->caps().mDynamicFrontFace;
        key.mDynamicTests = key.mDynamicFrontFace;
        if (!key.mDynamicFrontFace)
            key.mClockwise = out.mClockwise;
        key.mSamples = pass.mSamples;
        key.mAlphaToCoverage = key.mAlphaToCoverage && pass.mSamples != VK_SAMPLE_COUNT_1_BIT;
        // Equal depth keeps the prepass's coverage and fade holes.
        if (pass.mPhase == Clockwork::DrawPhase::BeforeResolve && prepassed && key.mDepthWrite
            && key.mDepthCompare == VK_COMPARE_OP_GREATER_OR_EQUAL)
        {
            key.mDepthCompare = VK_COMPARE_OP_EQUAL;
            key.mDepthWrite = false;
            key.mAlphaToCoverage = false;
        }
        // Unprepassed opaque statics cut the fade holes themselves.
        key.mFadeHoles = !casting && !prepass && !transparentDepth && !fadeDepth && !distortion && !pass.mPrecipitation
            && range.mFade == FadePhase::None && range.mSource == DrawSource::Static
            && range.mSplit != FadeSplit::Steady && key.mDepthWrite
            && key.mDepthCompare == VK_COMPARE_OP_GREATER_OR_EQUAL;
        if (key.mFadeHoles && pass.mReflection && program.mTemplate == "compatibility/objects"
            && mDevice.mDevice->caps().mEntry == Vulkan::Entry::Vulkan12 && mDevice.mDevice->caps().mHelperDemote)
        {
            out.mProgram = twin(
                scene, *source, false, false, plainAlpha, dither, FadePhase::None, sLayerDemote, waterSide, clip);
            if (out.mProgram == nullptr)
                return RangeVerdict::NoTwin;
            key.mVertex = out.mProgram->mVertexHash;
            key.mFragment = out.mProgram->mFragmentHash;
        }
        const auto particle = program.mDefines.find("particle");
        out.mSwapHoles = waterSide && !front && !transparentDepth && !fadeDepth && !dither
            && range.mFade == FadePhase::None && program.mTemplate == "compatibility/objects"
            && (particle == program.mDefines.end() || particle->second != "1");
        if (out.mSwapHoles)
            key.mFadeHoles = true;
        if (fadeColour)
        {
            // The fade is the alpha; coverage would apply it twice.
            key.mAlphaToCoverage = false;
            key.mNormalsWrite = false;
            // Only the actor's nearest surface takes colour.
            if (range.mFade == FadePhase::Layer || range.mFade == FadePhase::Opacity)
            {
                key.mDepthCompare = VK_COMPARE_OP_EQUAL;
                key.mDepthWrite = false;
            }
            constexpr std::uint32_t alpha = VK_COLOR_COMPONENT_A_BIT;
            if (range.mFade == FadePhase::Opacity)
            {
                // Blending keeps the puddle mark out of the alpha.
                key.mSourceFactor = VK_BLEND_FACTOR_ONE;
                key.mDestinationFactor = VK_BLEND_FACTOR_ZERO;
                key.mBlendOp = VK_BLEND_OP_ADD;
                key.mColourMask = alpha;
            }
            else if (range.mFade == FadePhase::Cover)
            {
                // Only parts that hide what lies behind cover the body.
                if (!key.mBlend || key.mBlendOp != VK_BLEND_OP_ADD
                    || key.mDestinationFactor != VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA)
                    return RangeVerdict::Skip;
                key.mBlendOp = VK_BLEND_OP_MIN;
                key.mColourMask = alpha;
                key.mDepthWrite = false;
            }
            else if (range.mFade == FadePhase::Layer)
            {
                // The alpha holds the body's share of the fade.
                key.mSourceFactor = VK_BLEND_FACTOR_DST_ALPHA;
                key.mDestinationFactor = VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
                key.mBlendOp = VK_BLEND_OP_ADD;
            }
        }
        if (pass.mReflectionProbe)
        {
            key.mFragment = 0;
            key.mDepthOnly = true;
            key.mSlotSurface = false;
            key.mSlotWrite = false;
            key.mFadeHoles = false;
            key.mDepthWrite = false;
            key.mDepthCompare = VK_COMPARE_OP_GREATER_OR_EQUAL;
            key.mBlend = false;
            key.mStencil = false;
            key.mAlphaToCoverage = false;
            key.mColourMask = 0;
            key.mNormalsFormat = VK_FORMAT_UNDEFINED;
        }
        if (!casting && !prepass && !transparentDepth && !fadeDepth && !distortion && !pass.mReflectionProbe
            && (program.mTemplate == "compatibility/objects" || program.mTemplate == "compatibility/terrain"))
            key.mLocalSlots = pass.mLocalCount != 0 && range.mLocalSlots;
        key.mParticleCorners = range.mEffect && !key.mDepthOnly;
        // Line depth need not equal the filled depth.
        if (key.mPolygonLine && key.mDepthCompare == VK_COMPARE_OP_EQUAL)
        {
            key.mDepthCompare = VK_COMPARE_OP_GREATER_OR_EQUAL;
            // One slope nearer covers a sample off the edge.
            key.mOffsetFactor = (key.mOffset ? key.mOffsetFactor : 0.f) + 1.f;
            key.mOffsetUnits = (key.mOffset ? key.mOffsetUnits : 0.f) + 1.f;
            key.mOffset = true;
        }
        // Terrain layers share the base layer's prepass surface.
        key.mSlotRead = pass.mSlotRead && pass.mPhase == Clockwork::DrawPhase::BeforeResolve
            && (prepassed || program.mTemplate == "compatibility/terrain") && !fadeColour
            && key.mDepthCompare == VK_COMPARE_OP_EQUAL
            && (program.mTemplate == "compatibility/objects" || program.mTemplate == "compatibility/terrain"
                || program.mTemplate == "compatibility/groundcover");
        return RangeVerdict::Draw;
    }

    GpuScene::Vk::RangeVerdict GpuScene::Vk::sourceKeys(GpuScene& scene, const Clockwork::DrawPass& pass,
        PreparedRange range, const osg::Program* depthProgram, bool prepassed, std::uint16_t layer,
        std::vector<RangeKey>& keys)
    {
        const std::size_t first = keys.size();
        RangeVerdict verdict = RangeVerdict::Skip;
        for (const DrawSource source : { DrawSource::Static, DrawSource::Dynamic, DrawSource::Mutable })
        {
            // Only statics split their fades; only dynamics fade.
            if (source == DrawSource::Static ? range.mFade != FadePhase::None : range.mSplit != FadeSplit::Whole)
                continue;
            range.mSource = source;
            RangeKey key;
            const RangeVerdict own = rangeKey(scene, pass, range, depthProgram, prepassed, layer, key);
            if (own == RangeVerdict::NoTwin)
                return own;
            if (own != RangeVerdict::Draw)
                continue;
            verdict = own;
            if (std::none_of(keys.begin() + static_cast<std::ptrdiff_t>(first), keys.end(),
                    [&](const RangeKey& other) { return other.mKey == key.mKey && other.mProgram == key.mProgram; }))
                keys.push_back(std::move(key));
        }
        return verdict;
    }

    bool GpuScene::Vk::admit(Id bucket, VkPipeline pipeline, const RangeKey& key)
    {
        if (bucket >= mReadiness.size())
            return pipeline != VK_NULL_HANDLE;
        Readiness& state = mReadiness[bucket];
        if (pipeline == VK_NULL_HANDLE)
        {
            if (state == Readiness::Ready)
                ++mHeldLate;
            if (state == Readiness::Ready || state == Readiness::Held)
                mHeldTouched.push_back(bucket);
            state = Readiness::Missed;
            std::vector<RangeKey>& needs = mNeeds[bucket];
            if (std::none_of(needs.begin(), needs.end(), [&](const RangeKey& need) { return need.mKey == key.mKey; }))
                needs.push_back(key);
            return false;
        }
        if (state == Readiness::Held)
        {
            state = Readiness::Seen;
            mHeldTouched.push_back(bucket);
        }
        return state == Readiness::Ready;
    }

    bool GpuScene::Vk::profileKeys(GpuScene& scene, const Bucket& bucket, const Clockwork::PassProfile& profile,
        std::uint16_t layer, std::vector<RangeKey>& keys, const osg::Program* postDepth)
    {
        if (profile.mColourFormat == VK_FORMAT_UNDEFINED || bucket.mProgram == nullptr)
            return false;
        const std::size_t first = keys.size();
        const osg::StateSet& state = *bucket.mStateSet;
        PreparedRange range;
        range.mStateSet = &state;
        range.mProgram = bucket.mProgram.get();
        Clockwork::DrawPass pass;
        pass.mScene.mWireframe = profile.mWireframe;
        bool complete = true;
        const auto take = [&](const Clockwork::DrawPass& in, const osg::Program* depthProgram, bool prepassed) {
            const std::size_t from = keys.size();
            const RangeVerdict verdict = sourceKeys(scene, in, range, depthProgram, prepassed, layer, keys);
            complete = complete && verdict != RangeVerdict::NoTwin;
            for (std::size_t index = from; index < keys.size(); ++index)
                keys[index].mKey.mLocalSlots = true;
            return verdict == RangeVerdict::Draw;
        };
        const std::string& bin = state.getBinName();
        if (bin == "Distortion")
        {
            if (profile.mDistortionFormat == VK_FORMAT_UNDEFINED)
                return complete;
            pass.mPhase = Clockwork::DrawPhase::Distortion;
            pass.mColourFormat = profile.mDistortionFormat;
            take(pass, nullptr, false);
            return complete;
        }
        pass.mDepthFormat = profile.mDepthFormat;
        pass.mSamples = profile.mSamples;
        bool prepassed = false;
        if (profile.mPrepass && bucket.mOrder == BinOrder::State && prepassBin(state.getRenderBinMode(), bucket.mBin)
            && prepassRestBucket(state))
        {
            pass.mPhase = Clockwork::DrawPhase::Prepass;
            if (mDevice.mDevice->caps().mEntry == Vulkan::Entry::Vulkan12 && profile.mSamples != VK_SAMPLE_COUNT_1_BIT)
                pass.mColourFormat = profile.mColourFormat;
            pass.mSlotSurface = profile.mSlotSurface;
            prepassed = take(pass, nullptr, false);
            // Frames without live slots draw the masked twin.
            if (prepassed && profile.mSlotSurface)
            {
                pass.mSlotIdle = true;
                take(pass, nullptr, false);
                pass.mSlotIdle = false;
            }
            pass.mSlotSurface = false;
        }
        const bool firstPerson = firstPersonBin(bucket.mBin, bin);
        if (!firstPerson && modeOn(state, GL_BLEND, false))
        {
            pass.mPhase = Clockwork::DrawPhase::Prepass;
            pass.mSamples = profile.mFirstPersonSamples;
            pass.mColourFormat
                = mDevice.mDevice->caps().mEntry == Vulkan::Entry::Vulkan12 && pass.mSamples != VK_SAMPLE_COUNT_1_BIT
                ? profile.mColourFormat
                : VK_FORMAT_UNDEFINED;
            take(pass, nullptr, false);
        }
        pass.mPhase = firstPerson ? Clockwork::DrawPhase::FirstPerson : Clockwork::DrawPhase::BeforeResolve;
        pass.mColourFormat = profile.mColourFormat;
        pass.mNormalsFormat = profile.mNormalsFormat;
        pass.mSamples = firstPerson ? profile.mFirstPersonSamples : profile.mSamples;
        pass.mSlotRead = profile.mSlotSurface;
        take(pass, nullptr, prepassed);
        if (prepassed)
        {
            take(pass, nullptr, false);
            if (bucket.mSplitsFades)
            {
                range.mSplit = FadeSplit::Steady;
                take(pass, nullptr, false);
                range.mSplit = FadeSplit::Whole;
            }
        }
        // A body's colour reads the alpha its phases wrote.
        if (bucket.mFade == FadePhase::Layer || bucket.mFade == FadePhase::Blended)
        {
            for (const FadePhase phase :
                { bucket.mFade, bucket.mFade == FadePhase::Layer ? FadePhase::Opacity : FadePhase::Cover })
            {
                range.mFade = phase;
                take(pass, nullptr, false);
            }
            range.mFade = FadePhase::None;
        }
        if (mLayersActive && (layer & sLayerFront) != 0)
        {
            range.mFront = true;
            take(pass, nullptr, false);
            range.mFront = false;
        }
        else if (mLayersActive && layer != 0)
        {
            range.mLayer = LayerRound::All;
            range.mFade = bucket.mFade;
            const std::size_t stores = keys.size();
            take(pass, nullptr, false);
            if (bucket.mFade == FadePhase::None)
            {
                // Slot-free frames draw them slotless; statics may skip world tests.
                const std::size_t last = keys.size();
                for (std::size_t index = stores; index < last; ++index)
                    for (const bool world : { true, false })
                    {
                        RangeKey trimmed = keys[index];
                        trimmed.mKey.mLocalSlots = false;
                        trimmed.mKey.mLocalWorld = world;
                        keys.push_back(std::move(trimmed));
                    }
            }
            range.mLayer = LayerRound::None;
            range.mFade = FadePhase::None;
        }
        if (profile.mPostDepth && bin == "DepthSortedBin")
        {
            pass.mPhase = Clockwork::DrawPhase::TransparentDepth;
            pass.mColourFormat = VK_FORMAT_UNDEFINED;
            pass.mNormalsFormat = VK_FORMAT_UNDEFINED;
            pass.mSamples = profile.mPostDepthSamples;
            osg::ref_ptr<const osg::Program> depthProgram = postDepth;
            if (depthProgram == nullptr)
                depthProgram = scene.mShaderManager.getProgram("depthclipped", {}, nullptr, {},
                    Shader::ProgramCapability::Instanced | Shader::ProgramCapability::ArrayMaterial);
            take(pass, depthProgram.get(), false);
        }
        addCornerKeys(keys, first);
        return complete;
    }

    void GpuScene::Vk::addCornerKeys(std::vector<RangeKey>& keys, std::size_t first)
    {
        // Lua may show any particle model as an effect.
        const std::size_t last = keys.size();
        for (std::size_t index = first; index < last; ++index)
        {
            const RangeKey& key = keys[index];
            // Effects are dynamic, so they keep the world test.
            if (key.mProgram == nullptr || key.mKey.mDepthOnly || key.mKey.mParticleCorners || !key.mKey.mLocalWorld
                || key.mProgram->mDefines.contains("OPENMW_PULL_VERTEX")
                || (key.mProgram->mFragmentConstants & (1u << Clockwork::sParticleCornersConstant)) == 0)
                continue;
            RangeKey corners = key;
            corners.mKey.mParticleCorners = true;
            keys.push_back(std::move(corners));
        }
    }

    bool GpuScene::Vk::materialKeys(GpuScene& scene, const Bucket& bucket, const Clockwork::PassProfile& profile,
        VkFormat sampledDepth, bool sky, bool water, const MaterialPrograms& programs, std::vector<RangeKey>& keys)
    {
        const std::size_t waits = mTwinWaits;
        const std::size_t first = keys.size();
        const std::uint16_t layer = layerKind(scene, bucket);
        bool complete = profileKeys(scene, bucket, profile, layer, keys, programs.mPostDepth.get());
        const std::size_t own = keys.size();
        PreparedRange range;
        range.mStateSet = bucket.mStateSet.get();
        range.mProgram = bucket.mProgram.get();
        const auto take
            = [&](const Clockwork::DrawPass& pass, bool prepassed = false, const osg::Program* depth = nullptr) {
                  if (sourceKeys(scene, pass, range, depth, prepassed, layer, keys) == RangeVerdict::NoTwin)
                      complete = false;
              };
        if (bucket.mStateSet->getBinName() == "Distortion")
            return complete && mTwinWaits == waits;

        // Unprepassed views draw both steady and fading statics.
        const auto colour = [&](const Clockwork::DrawPass& pass, bool prepassed) {
            take(pass, prepassed);
            if (bucket.mSplitsFades)
            {
                range.mSplit = FadeSplit::Steady;
                take(pass, prepassed);
                range.mSplit = FadeSplit::Whole;
            }
        };
        Clockwork::DrawPass pass;
        pass.mScene.mWireframe = profile.mWireframe;
        pass.mColourFormat = profile.mColourFormat;
        if (sky)
        {
            colour(pass, false);
            // Reflections draw the sky over their own depth.
            pass.mDepthFormat = profile.mDepthFormat;
            for (const bool mirrored : { false, true })
            {
                pass.mMirrored = mirrored;
                colour(pass, false);
            }
            return complete && mTwinWaits == waits;
        }
        pass.mDepthFormat = profile.mDepthFormat;
        pass.mNormalsFormat = profile.mNormalsFormat;
        const bool firstPerson = firstPersonBin(bucket.mBin, bucket.mStateSet->getBinName());
        const auto& caps = mDevice.mDevice->caps();
        const bool layers = caps.mLayerAtomics && caps.mPixelInterlock
            && (profile.mSamples == VK_SAMPLE_COUNT_1_BIT || caps.mPostDepthCoverage || caps.mSampleRateShading);
        pass.mSamples = firstPerson ? profile.mFirstPersonSamples : profile.mSamples;
        pass.mPhase = firstPerson ? Clockwork::DrawPhase::FirstPerson : Clockwork::DrawPhase::BeforeResolve;
        pass.mSlotRead = profile.mSlotSurface;
        const bool prepassed = profile.mPrepass && bucket.mOrder == BinOrder::State
            && prepassBin(bucket.mStateSet->getRenderBinMode(), bucket.mBin) && prepassRestBucket(*bucket.mStateSet);
        for (const int local : { 0, 1 })
        {
            pass.mLocalCount = local;
            colour(pass, prepassed);
            // Dynamic opaque ranges can bypass static prepass buckets.
            colour(pass, false);
            if (!firstPerson && bucket.mOrder == BinOrder::Depth && bucket.mFade == FadePhase::None
                && profile.mSamples == VK_SAMPLE_COUNT_1_BIT)
            {
                Clockwork::DrawPass ordered = pass;
                ordered.mPhase = Clockwork::DrawPhase::AfterResolve;
                RangeKey generic;
                if (rangeKey(scene, ordered, range, nullptr, false, 0, generic) == RangeVerdict::Draw
                    && streamKey(generic))
                {
                    range.mStream = 0;
                    RangeKey pulled;
                    if (rangeKey(scene, ordered, range, nullptr, false, 0, pulled) == RangeVerdict::Draw)
                    {
                        keys.push_back(std::move(pulled));
                    }
                    else
                        complete = false;
                    range.mStream = sInvalid;
                }
            }
            if ((layer & sLayerFront) != 0 && layers)
            {
                range.mFront = true;
                take(pass);
                range.mFront = false;
            }
            else if (layer != 0 && layers)
            {
                range.mLayer = LayerRound::All;
                range.mFade = bucket.mFade;
                take(pass);
                // Static stores off mapped lights draw world-free.
                if (local == 0 && bucket.mFade == FadePhase::None)
                {
                    range.mLocalWorld = false;
                    take(pass);
                    range.mLocalWorld = true;
                }
                range.mLayer = LayerRound::None;
                range.mFade = FadePhase::None;
            }
            if (bucket.mFade != FadePhase::None)
            {
                for (const FadePhase fade : { FadePhase::Depth, bucket.mFade,
                         bucket.mFade == FadePhase::Layer ? FadePhase::Opacity : FadePhase::Cover })
                {
                    range.mFade = fade;
                    take(pass);
                    range.mWaterSide = 1;
                    take(pass);
                    range.mWaterSide = 0;
                }
                range.mFade = FadePhase::None;
            }
        }

        // Maps and reflections have one sample and no normals.
        pass.mSlotRead = false;
        pass.mPhase = Clockwork::DrawPhase::All;
        pass.mSamples = VK_SAMPLE_COUNT_1_BIT;
        pass.mNormalsFormat = VK_FORMAT_UNDEFINED;
        pass.mLocalCount = 0;
        for (const bool mirrored : { false, true })
        {
            pass.mMirrored = mirrored;
            colour(pass, false);
            pass.mReflection = true;
            colour(pass, false);
            pass.mReflection = false;
            if (bucket.mFade != FadePhase::None)
            {
                // Only the main view splits draws at the water.
                for (const FadePhase fade : { FadePhase::Depth, bucket.mFade,
                         bucket.mFade == FadePhase::Layer ? FadePhase::Opacity : FadePhase::Cover })
                {
                    range.mFade = fade;
                    take(pass);
                }
                range.mFade = FadePhase::None;
            }
        }
        pass.mMirrored = false;

        if (water)
        {
            // The probe draws after the resolve, as probeReflection does.
            pass.mReflectionProbe = true;
            pass.mPhase = Clockwork::DrawPhase::AfterResolve;
            pass.mSamples = profile.mSamples;
            pass.mColourFormat
                = mDevice.mDevice->caps().mEntry == Vulkan::Entry::Vulkan12 && profile.mSamples != VK_SAMPLE_COUNT_1_BIT
                ? profile.mColourFormat
                : VK_FORMAT_UNDEFINED;
            take(pass);
            pass.mReflectionProbe = false;
        }

        // Precipitation prepares the roof even in clear weather.
        Clockwork::DrawPass roof;
        roof.mPrecipitation = true;
        roof.mDepthFormat = sampledDepth;
        take(roof, false, programs.mRoof.get());

        if (profile.mShadowFormat != VK_FORMAT_UNDEFINED)
        {
            Clockwork::DrawPass cast;
            cast.mDepthFormat = profile.mShadowFormat;
            const auto shadow = [&] {
                PreparedRange saved = range;
                if (scene.prepareCasting(range, cast, bucket.mGrass))
                    take(cast);
                range = saved;
            };
            cast.mShadowMap = 0;
            cast.mCasting = profile.mCasting;
            shadow();
            // Cascades draw steady statics apart from fading ones.
            if (bucket.mSplitsFades)
            {
                range.mSplit = FadeSplit::Steady;
                shadow();
                range.mSplit = FadeSplit::Whole;
            }
            cast.mSunBlockers = true;
            cast.mCasting = {};
            cast.mColourFormat = Clockwork::blockerFormat(mDevice.mDevice->caps());
            shadow();
            cast.mSunBlockers = false;
            cast.mColourFormat = VK_FORMAT_UNDEFINED;
            cast.mShadowMap.reset();
            cast.mShadowSlot = 0;
            cast.mCasting = profile.mCasting;
            cast.mCasting.mClamp = false;
            shadow();
            cast.mShadowPass = 1;
            cast.mCasting = {};
            cast.mCasting.mClamp = false;
            shadow();
            cast.mShadowSlot.reset();
            cast.mShadowPass = 0;
            cast.mWorldFace = 0;
            cast.mCasting = profile.mCasting;
            cast.mCasting.mClamp = false;
            cast.mCasting.mFrontFaceCulling = false;
            shadow();
            // The GI sun map's casters leave colour, unlike cascades.
            if (scene.albedoReady())
            {
                cast.mWorldFace.reset();
                cast.mGiSun = true;
                cast.mCasting = profile.mCasting;
                shadow();
            }
        }

        addCornerKeys(keys, own);
        const std::size_t last = keys.size();
        for (std::size_t index = first; index < last; ++index)
        {
            const Clockwork::PipelineKey& key = keys[index].mKey;
            // Effect roots mask normals off any model.
            if (key.mNormalsFormat == VK_FORMAT_UNDEFINED || !key.mNormalsWrite || key.mBlend || key.mDepthOnly)
                continue;
            RangeKey masked = keys[index];
            masked.mKey.mNormalsWrite = false;
            keys.push_back(std::move(masked));
        }
        return complete && mTwinWaits == waits;
    }

    bool GpuScene::prepareMaterials(std::span<const MaterialRecipe> materials,
        std::span<const Clockwork::PassProfile> profiles, std::uint32_t sampledDepth, bool mirrored)
    {
        if (mVk == nullptr)
            return true;
        Vk& vk = *mVk;
        bool complete = true;
        std::vector<Vk::RangeKey> keys;
        // Lookups once per call; the shader lock is contended.
        const auto capabilities = Shader::ProgramCapability::Instanced | Shader::ProgramCapability::ArrayMaterial;
        Vk::MaterialPrograms programs;
        programs.mRoof = mShaderManager.getProgram("depthclipped", { { "roofMap", "1" } }, nullptr, {}, capabilities);
        if (std::any_of(profiles.begin(), profiles.end(), [](const auto& profile) { return profile.mPostDepth; }))
            programs.mPostDepth = mShaderManager.getProgram("depthclipped", {}, nullptr, {}, capabilities);
        struct Lookup
        {
            bool mWater = false;
            // Full program of actor objects, for their fade variants.
            osg::ref_ptr<const osg::Program> mFull;
        };
        // Parts on left bones draw clockwise, as attach() turns them.
        std::vector<MaterialRecipe> flipped;
        if (mirrored)
            for (const MaterialRecipe& material : materials)
            {
                MaterialRecipe& copy = flipped.emplace_back(material);
                copy.mState = copyMaterialState(*material.mState);
                copy.mState->setAttributeAndModes(new osg::FrontFace(osg::FrontFace::CLOCKWISE));
            }
        const std::span<const MaterialRecipe> recipes = mirrored ? std::span<const MaterialRecipe>(flipped) : materials;
        std::vector<Lookup> lookups(recipes.size());
        for (std::size_t i = 0; i < recipes.size(); ++i)
        {
            const MaterialRecipe& material = recipes[i];
            const auto description = mShaderManager.describeProgram(*material.mProgram);
            lookups[i].mWater = description.has_value() && description->mTemplate == "compatibility/water";
            if (!material.mActor || !description.has_value() || description->mTemplate != "compatibility/objects")
                continue;
            lookups[i].mFull = mShaderManager.getInstancedProgram(*material.mProgram, sMaterialMode, true, false);
            if (lookups[i].mFull == nullptr)
                throw Clockwork::PreparationError{};
        }
        const Clockwork::PassProfile* profile = nullptr;
        const auto prepare = [&](const MaterialRecipe& material, bool water, FadePhase fade = FadePhase::None) {
            keys.clear();
            Bucket bucket;
            bucket.mStateSet = material.mState;
            bucket.mProgram = material.mProgram;
            bucket.mBin = material.mState->getBinNumber();
            bucket.mNested = material.mState->getNestRenderBins();
            bucket.mFade = fade;
            bucket.mGrass = material.mGrass;
            const osg::StateSet& state = *material.mState;
            const std::string& bin = state.getBinName();
            if (state.useRenderBinDetails() && (bucket.mNested || bucket.mBin != 0))
            {
                if (bin == "TraversalOrderBin"
                    || ((bucket.mBin == RenderBin_Sky || bucket.mBin == RenderBin_SunGlare) && bin == "RenderBin"))
                    bucket.mOrder = BinOrder::Traversal;
                else if (bin == "DepthSortedBin" || bin == "SORT_BACK_TO_FRONT")
                    bucket.mOrder = BinOrder::Depth;
            }
            const auto* depth = dynamic_cast<const osg::Depth*>(state.getAttribute(osg::StateAttribute::DEPTH));
            bucket.mSplitsFades = bucket.mOrder == BinOrder::State
                && (depth == nullptr || (depth->getWriteMask() && depth->getFunction() != osg::Depth::EQUAL));
            const std::size_t waits = vk.mTwinWaits;
            if (!vk.materialKeys(
                    *this, bucket, *profile, static_cast<VkFormat>(sampledDepth), material.mSky, water, programs, keys))
            {
                // A failed twin leaves its material undrawn, as in play.
                if (vk.mTwinWaits == waits)
                    Log(Debug::Warning) << "Material shader failed: " << material.mProgram->getName();
                else
                    complete = false;
            }
            // Builds finish in the caller's drain.
            for (const Vk::RangeKey& key : keys)
            {
                vk.mGraphics->request(key.mKey, key.mProgram);
                if (key.mSwapHoles)
                {
                    Clockwork::PipelineKey steady = key.mKey;
                    steady.mFadeHoles = false;
                    vk.mGraphics->request(steady, key.mProgram);
                }
            }
        };
        for (const Clockwork::PassProfile& current : profiles)
        {
            profile = &current;
            for (std::size_t i = 0; i < recipes.size(); ++i)
            {
                const MaterialRecipe& material = recipes[i];
                prepare(material, lookups[i].mWater);
                if (lookups[i].mFull == nullptr)
                    continue;
                const bool firstPerson = firstPersonBin(material.mState->getBinNumber(), material.mState->getBinName());
                for (const bool full : { false, true })
                {
                    // Batched parts drop the winding; unbatched ones fade with it.
                    if (mirrored && full)
                        continue;
                    MaterialRecipe actor = material;
                    actor.mState = copyMaterialState(*material.mState);
                    if (!mirrored)
                        actor.mState->removeAttribute(osg::StateAttribute::FRONTFACE);
                    if (full)
                        actor.mProgram = lookups[i].mFull;
                    if (!mirrored)
                        prepare(actor, false);
                    actor.mState->setDefine("ditherFade");
                    prepare(actor, false);
                    actor.mState->removeDefine("ditherFade");
                    const bool blended = (actor.mState->getMode(GL_BLEND) & osg::StateAttribute::ON) != 0;
                    // The first-person bin outranks the transparency updater's.
                    if (!firstPerson)
                        actor.mState->setRenderingHint(osg::StateSet::TRANSPARENT_BIN);
                    if (!blended)
                        actor.mState->setAttributeAndModes(new osg::BlendFunc, osg::StateAttribute::ON);
                    // Parts under an updater never batch into full programs.
                    if (!firstPerson || !full)
                        prepare(actor, false);
                    // Fade twins sort among blended objects.
                    actor.mState->setRenderingHint(osg::StateSet::TRANSPARENT_BIN);
                    actor.mState->setDefine("fadeBlend");
                    prepare(actor, false, blended ? FadePhase::Blended : FadePhase::Layer);
                }
            }
        }
        return complete;
    }

    void GpuScene::setPassProfile(const Clockwork::PassProfile& profile)
    {
        if (mVk != nullptr)
            mVk->mProfile = profile;
    }

    bool GpuScene::prepareProfile()
    {
        if (mVk == nullptr || mVk->mGraphics == nullptr || twinsPending())
            return false;
        Vk& vk = *mVk;
        if (vk.mProfile.mColourFormat == VK_FORMAT_UNDEFINED || vk.mProfile == vk.mPreparedProfile)
            return false;
        // Loading prepares the first profile through the materials.
        const bool first = vk.mPreparedProfile.mColourFormat == VK_FORMAT_UNDEFINED;
        vk.mPreparedProfile = vk.mProfile;
        if (first)
            return false;
        prepareWishes(vk.mProfile.mSlotSurface, nullptr, false);
        return true;
    }

    void GpuScene::prepareWishes(bool slotSurface, const Clockwork::PostWish* post, bool dropSlots)
    {
        if (mVk == nullptr || mVk->mGraphics == nullptr)
            return;
        Vk& vk = *mVk;
        Clockwork::PassProfile profile = vk.mProfile;
        profile.mSlotSurface = slotSurface;
        if (post != nullptr)
        {
            profile.mNormalsFormat = post->mNormalsFormat;
            profile.mDistortionFormat = post->mDistortionFormat;
            profile.mPostDepth = post->mPostDepth;
        }
        // Every captured bucket, drawn or not, as settle requests them.
        std::vector<std::pair<Id, Bucket>> peeks;
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            for (std::size_t id = 0; id < mBuckets.size(); ++id)
            {
                const Bucket& bucket = mBuckets[id];
                if (bucket.mFree || bucket.mStateSet == nullptr || bucket.mProgram == nullptr)
                    continue;
                Bucket& peek = peeks.emplace_back(static_cast<Id>(id), Bucket{}).second;
                peek.mStateSet = bucket.mStateSet;
                peek.mProgram = bucket.mProgram;
                peek.mOrder = bucket.mOrder;
                peek.mBin = bucket.mBin;
                peek.mFade = bucket.mFade;
                peek.mSplitsFades = bucket.mSplitsFades;
            }
        }
        std::vector<Vk::RangeKey> keys;
        // New twins compile here, behind the discovery screen.
        const bool posted = std::exchange(vk.mPostTwins, false);
        for (const auto& [id, peek] : peeks)
            vk.profileKeys(*this, peek, profile, id < vk.mLayerKinds.size() ? vk.mLayerKinds[id] : 0, keys);
        vk.mPostTwins = posted;
        for (const Vk::RangeKey& key : keys)
            vk.mGraphics->request(key.mKey, key.mProgram);
        if (!dropSlots)
            return;
        // Prepared slot keys of uncaptured materials lose the surface.
        using Stages = std::pair<std::uint64_t, std::uint64_t>;
        std::map<Stages, std::shared_ptr<const Shader::SpirvProgram>> programs;
        for (const auto& [request, program] : mShaderManager.spirvPrograms())
        {
            programs.try_emplace({ program->mVertexHash, program->mFragmentHash }, program);
            programs.try_emplace({ program->mVertexHash, 0 }, program);
        }
        for (Clockwork::PipelineKey key : vk.mGraphics->keys())
        {
            if (!key.mSlotSurface && !key.mSlotWrite && !key.mSlotRead)
                continue;
            const auto program = programs.find({ key.mVertex, key.mFragment });
            if (program == programs.end())
                continue;
            key.mSlotSurface = false;
            key.mSlotWrite = false;
            key.mSlotRead = false;
            vk.mGraphics->request(key, program->second);
        }
    }

    void GpuScene::settlePipelines(std::vector<Id>& fresh, std::uint32_t buckets)
    {
        Vk& vk = *mVk;
        vk.mReadiness.resize(buckets, Vk::Readiness::Held);
        vk.mHeldFade.resize(buckets, 0);
        // A reused id starts over like a fresh bucket.
        thread_local std::vector<Id> recycled;
        recycled.clear();
        for (const Id bucket : vk.mRecycled)
        {
            if (bucket >= buckets)
                continue;
            vk.mReadiness[bucket] = Vk::Readiness::Held;
            vk.mHeldFade[bucket] = 0;
            vk.mNeeds.erase(bucket);
            if (bucket < vk.mLayerKinds.size())
                recycled.push_back(bucket);
        }
        vk.mRecycled.clear();
        const float clock = fadeClock();
        vk.mHeldCommands = 0;
        vk.mHeldLate = 0;
        vk.mHeldViews = 0;
        thread_local std::vector<Id> candidates;
        candidates.clear();
        candidates.insert(candidates.end(), vk.mPending.begin(), vk.mPending.end());
        candidates.insert(candidates.end(), fresh.begin(), fresh.end());
        candidates.insert(candidates.end(), vk.mHeldTouched.begin(), vk.mHeldTouched.end());
        std::sort(candidates.begin(), candidates.end());
        candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
        vk.mPending.clear();
        vk.mHeldTouched.clear();
        fresh.clear();
        thread_local std::vector<std::pair<Id, Bucket>> peeks;
        peeks.clear();
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            for (const Id bucket : candidates)
            {
                Vk::Readiness& state = vk.mReadiness[bucket];
                if (mBuckets[bucket].mFree)
                {
                    state = Vk::Readiness::Held;
                    vk.mNeeds.erase(bucket);
                    continue;
                }
                // A skipped bucket waits one frame to fade in.
                if (state == Vk::Readiness::Seen && vk.mHeldFade[bucket] == 1)
                {
                    vk.mHeldFade[bucket] = 2;
                    mBuckets[bucket].mBorn = clock;
                    mBatchesDirty = true;
                    vk.mHeldTouched.push_back(bucket);
                    continue;
                }
                if (state == Vk::Readiness::Seen)
                {
                    state = Vk::Readiness::Ready;
                    vk.mHeldFade[bucket] = 0;
                    vk.mNeeds.erase(bucket);
                }
                if (state == Vk::Readiness::Ready)
                    continue;
                Bucket& peek = peeks.emplace_back(bucket, Bucket{}).second;
                peek.mStateSet = mBuckets[bucket].mStateSet;
                peek.mProgram = mBuckets[bucket].mProgram;
                peek.mOrder = mBuckets[bucket].mOrder;
                peek.mBin = mBuckets[bucket].mBin;
                peek.mFade = mBuckets[bucket].mFade;
                peek.mSplitsFades = mBuckets[bucket].mSplitsFades;
            }
        }
        // Blend never changes, so each bucket's kind is found once.
        const std::size_t known = vk.mLayerKinds.size();
        for (std::size_t id = known; id < buckets; ++id)
            recycled.push_back(static_cast<Id>(id));
        // A kind waiting on its base twin is found again.
        if (!vk.mLayerRetry.empty())
        {
            for (const Id id : vk.mLayerRetry)
                if (id < known && id < buckets)
                    recycled.push_back(id);
            vk.mLayerRetry.clear();
            std::sort(recycled.begin(), recycled.end());
            recycled.erase(std::unique(recycled.begin(), recycled.end()), recycled.end());
        }
        if (!recycled.empty())
        {
            thread_local std::vector<Bucket> added;
            added.clear();
            {
                const std::lock_guard<std::mutex> lock(mMutex);
                for (const Id id : recycled)
                {
                    Bucket& copy = added.emplace_back();
                    copy.mStateSet = mBuckets[id].mStateSet;
                    copy.mProgram = mBuckets[id].mProgram;
                    copy.mOrder = mBuckets[id].mOrder;
                    copy.mBin = mBuckets[id].mBin;
                    copy.mNested = mBuckets[id].mNested;
                    copy.mFade = mBuckets[id].mFade;
                }
            }
            vk.mLayerKinds.resize(std::max<std::size_t>(known, buckets), 0);
            vk.mSortedWrites.resize(vk.mLayerKinds.size(), 0);
            for (std::size_t index = 0; index < added.size(); ++index)
            {
                const std::size_t waits = vk.mTwinWaits;
                bool sorted = false;
                const std::uint16_t kind = vk.layerKind(*this, added[index], &sorted);
                if (vk.mTwinWaits != waits)
                    vk.mLayerRetry.push_back(recycled[index]);
                vk.mLayerKinds[recycled[index]] = kind;
                vk.mSortedWrites[recycled[index]] = static_cast<std::uint8_t>(sorted);
                if (kind != 0)
                    Log(Debug::Verbose) << "Bucket " << recycled[index] << " in bin " << added[index].mBin
                                        << ((kind & Vk::sLayerFront) != 0 ? " blends in front, kind "
                                                                          : " stores layers of kind ")
                                        << (kind & 7);
            }
        }
        thread_local std::vector<Vk::RangeKey> keys;
        thread_local std::vector<Id> born;
        born.clear();
        const Clockwork::CompileSite site("settle");
        for (const auto& [bucket, peek] : peeks)
        {
            keys.clear();
            const std::size_t waits = vk.mTwinWaits;
            const std::uint16_t layer = bucket < vk.mLayerKinds.size() ? vk.mLayerKinds[bucket] : 0;
            vk.profileKeys(*this, peek, vk.mProfile, layer, keys);
            // A compiling twin holds the bucket for the next settle.
            const bool compiling = vk.mTwinWaits != waits;
            const auto needs = vk.mNeeds.find(bucket);
            if (needs != vk.mNeeds.end())
                keys.insert(keys.end(), needs->second.begin(), needs->second.end());
            // Every missing key queues, even after an earlier miss.
            bool built = !keys.empty() && !compiling;
            for (const Vk::RangeKey& key : keys)
                built = vk.mGraphics->request(key.mKey, key.mProgram) != VK_NULL_HANDLE && built;
            Vk::Readiness& state = vk.mReadiness[bucket];
            state = built ? Vk::Readiness::Ready : Vk::Readiness::Held;
            if (built && vk.mHeldFade[bucket] == 1)
            {
                vk.mHeldFade[bucket] = 2;
                state = Vk::Readiness::Seen;
                vk.mHeldTouched.push_back(bucket);
                born.push_back(bucket);
            }
            else if (built)
                vk.mHeldFade[bucket] = 0;
            if (built)
                vk.mNeeds.erase(bucket);
            else if (!keys.empty() || compiling)
                vk.mPending.push_back(bucket);
        }
        if (!born.empty())
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            for (const Id bucket : born)
                mBuckets[bucket].mBorn = clock;
            mBatchesDirty = true;
        }
    }

    bool GpuScene::Vk::streamKey(const RangeKey& drawn)
    {
        if (drawn.mProgram == nullptr || drawn.mProgram->mTemplate != "compatibility/objects" || !drawn.mKey.mBlend
            || drawn.mKey.mDepthOnly || drawn.mKey.mParticleCorners
            || drawn.mKey.mTopology != VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST || drawn.mKey.mPolygonLine)
            return false;
        const auto defined = [&](const char* name) {
            const auto value = drawn.mProgram->mDefines.find(name);
            return value != drawn.mProgram->mDefines.end() && value->second != "0";
        };
        return defined("gpuInstanced") && defined("waterSide") && !defined("orderIndependent") && !defined("particle")
            && !defined("fadeBlend") && !defined("fadeCover") && !defined("ditherFade");
    }

    void GpuScene::prepareBlend(const Clockwork::DrawPass& input)
    {
        if (mVk == nullptr)
            return;
        Vk& vk = *mVk;
        vk.mBlendPrepared = false;
        vk.mStreamRanges = 0;
        vk.mStreamRecords = 0;
        vk.mStreamBytes = 0;
        vk.mDrawStaged.mStreamRanges = 0;
        vk.mDrawStaged.mStreamRecords = 0;
        vk.mDrawStaged.mStreamBytes = 0;
        if (!isEnabled() || Clockwork::drawView(input) != 0 || input.mReflection || input.mViewSlice.has_value()
            || input.mSamples != VK_SAMPLE_COUNT_1_BIT || vk.mLayersActive || !vk.mRunnable[Vk::StageOrderedStream])
            return;
        Clockwork::DrawPass pass = input;
        pass.mPhase = Clockwork::DrawPhase::AfterResolve;
        pass.mLayerPart = Clockwork::LayerPart::Whole;
        const std::lock_guard<std::mutex> lock(mMutex);
        const osg::Camera* const camera = pass.mCamera != nullptr ? pass.mCamera : mPrepassCamera;
        const auto record = mViews.find(ViewKey(mDispatchFrame, camera));
        if (record == mViews.end() || !record->second.mDispatched)
            return;
        const std::uint32_t view = record->second.mViewIndex;
        if (view >= vk.mOrderedSpans.size() || view >= vk.mOrderedItems.size())
            return;
        collectRanges(view, pass, vk.mBlendRanges);
        vk.mBlendFrame = mDispatchFrame;
        vk.mBlendPrepared = true;
        const auto [first, count] = vk.mOrderedSpans[view];
        if (count == 0)
            return;
        thread_local std::vector<std::uint32_t> vertices;
        thread_local std::vector<std::uint32_t> indices;
        vertices.assign(count, 0);
        indices.assign(count, 0);
        for (const OrderedItem& item : vk.mOrderedItems[view])
        {
            if (item.mSource != DrawSource::Static || item.mCommand < first || item.mCommand - first >= count)
                continue;
            vertices[item.mCommand - first] = item.mVertexCount;
            indices[item.mCommand - first] = item.mIndexCount;
        }
        struct Task
        {
            std::uint32_t mFirst, mCount, mCounts, mIndices, mReferences, mCommand;
        };
        static_assert(sizeof(Task) == 24);
        thread_local std::vector<Task> tasks;
        tasks.clear();
        constexpr VkDeviceSize limit = VkDeviceSize{ 32 } << 20;
        VkDeviceSize bytes = 0;
        for (PreparedRange& range : vk.mBlendRanges)
        {
            if (range.mSource != DrawSource::Static || range.mCount < 64 || range.mSlab || range.mFront
                || range.mFade != FadePhase::None || range.mLayer != LayerRound::None || range.mEffect
                || range.mGate != sInvalid || range.mOffset < first || range.mOffset - first > count
                || range.mCount > count - (range.mOffset - first))
                continue;
            Vk::RangeKey generic;
            if (vk.rangeKey(*this, pass, range, nullptr, false, 0, generic) != Vk::RangeVerdict::Draw
                || !Vk::streamKey(generic))
                continue;
            VkDeviceSize vertexCount = 0;
            VkDeviceSize indexCount = 0;
            bool valid = true;
            const std::uint32_t start = range.mOffset - first;
            for (std::uint32_t i = start; i < start + range.mCount; ++i)
            {
                valid = valid && vertices[i] != 0 && indices[i] != 0 && indices[i] % 3 == 0;
                vertexCount += vertices[i];
                indexCount += indices[i];
            }
            const VkDeviceSize indexAt = bytes + 32;
            const VkDeviceSize references = (indexAt + indexCount * 4 + 7) & ~VkDeviceSize{ 7 };
            const VkDeviceSize end = (references + vertexCount * 8 + 15) & ~VkDeviceSize{ 15 };
            if (!valid || end > limit)
                continue;
            PreparedRange pulled = range;
            pulled.mStream = static_cast<std::uint32_t>(bytes);
            Vk::RangeKey key;
            if (vk.rangeKey(*this, pass, pulled, nullptr, false, 0, key) != Vk::RangeVerdict::Draw)
                continue;
            const auto ready = [&](const Clockwork::PipelineKey& pipeline) {
                return Clockwork::CompileScope::allowed() ? vk.mGraphics->request(pipeline, key.mProgram)
                                                          : vk.mGraphics->find(pipeline, key.mProgram.get());
            };
            if (ready(key.mKey) == VK_NULL_HANDLE)
                continue;
            if (!record->second.mChunkSwaps && key.mSwapHoles)
            {
                key.mKey.mFadeHoles = false;
                if (ready(key.mKey) == VK_NULL_HANDLE)
                    continue;
            }
            range.mStream = pulled.mStream;
            range.mReferences = static_cast<std::uint32_t>(references);
            tasks.push_back(Task{ range.mOffset, range.mCount, start, static_cast<std::uint32_t>(indexAt),
                range.mReferences, range.mStream });
            vk.mStreamRecords += range.mCount;
            bytes = end;
        }
        if (tasks.empty())
            return;
        const auto fallback = [&] {
            for (PreparedRange& range : vk.mBlendRanges)
                range.mStream = sInvalid;
            vk.mStreamRecords = 0;
        };
        Vk::Arena& output = vk.mOrderedStreams[vk.mSlotIndex];
        const VkDeviceSize taskBytes = tasks.size() * sizeof(Task);
        const VkDeviceSize workBytes = taskBytes + vertices.size() * sizeof(std::uint32_t);
        if (!vk.grow(output, bytes, limit, false) || !vk.grow(vk.mStreamWork, workBytes) || output.mAddress == 0
            || vk.mStreamWork.mAddress == 0 || vk.mVertex.mAddress == 0)
        {
            fallback();
            return;
        }
        vk.mDevice.mRing->beginTimestamp("gpu.main.blend.stream");
        const VkCommandBuffer commands = vk.mDevice.mRing->commands();
        const Vulkan::Commands& dispatch = vk.mDevice.mDevice->commands();
        dispatch.barrier(commands,
            Vulkan::memoryBarrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT));
        vk.upload(vk.mStreamWork, 0, tasks.data(), taskBytes);
        vk.upload(vk.mStreamWork, taskBytes, vertices.data(), vertices.size() * sizeof(std::uint32_t));
        dispatch.barrier(commands,
            Vulkan::memoryBarrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
                VK_ACCESS_2_SHADER_READ_BIT));
        const std::array<VkDeviceAddress, 6> params{ vk.mCommand.mAddress, vk.mVisible.mAddress, vk.mIndex.mAddress,
            vk.mStreamWork.mAddress + taskBytes, vk.mStreamWork.mAddress, output.mAddress };
        if (!vk.dispatch(
                Vk::StageOrderedStream, params.data(), sizeof(params), static_cast<std::uint32_t>(tasks.size()), 1))
            fallback();
        else
        {
            dispatch.barrier(commands,
                Vulkan::memoryBarrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT
                        | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
                    VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT));
            vk.mStreamRanges = static_cast<std::uint32_t>(tasks.size());
            vk.mStreamBytes = vk.mStreamWork.mCapacity;
            for (const Vk::Arena& arena : vk.mOrderedStreams)
                vk.mStreamBytes += arena.mCapacity;
        }
        vk.mDevice.mRing->endTimestamp();
        vk.mDrawStaged.mStreamRanges = vk.mStreamRanges;
        vk.mDrawStaged.mStreamRecords = vk.mStreamRecords;
        vk.mDrawStaged.mStreamBytes = vk.mStreamBytes;
    }

    bool GpuScene::draw(const Clockwork::DrawPass& pass, bool* complete)
    {
        if (complete != nullptr)
            *complete = false;
        if (Clockwork::casting(pass))
            mCastersRecorded.store(false, std::memory_order_relaxed);
        if (mVk == nullptr || !isEnabled() || !mSupported.load(std::memory_order_relaxed))
            return false;
        Vk& vk = *mVk;
        const bool casting = Clockwork::casting(pass);
        const bool prepass
            = pass.mPhase == Clockwork::DrawPhase::Prepass || pass.mPhase == Clockwork::DrawPhase::PrepassSeed;
        const std::size_t drawView = Clockwork::drawView(pass);
        if (vk.mComputeSet == VK_NULL_HANDLE || vk.mCommand.mBuffer == VK_NULL_HANDLE)
            return false;
        CLOCKWORK_SCOPE("clockwork.draw");
        vk.mSkyView = pass.mSky;
        thread_local std::vector<PreparedRange> ranges;
        std::uint32_t viewIndex = 0;
        const VkRect2D whole{ { pass.mX, pass.mY }, { pass.mWidth, pass.mHeight } };
        // Blockers only count under the cascade's actor casters.
        thread_local std::vector<VkRect2D> areas;
        const auto actorAreas = [&](const ViewRecord& view) {
            areas.clear();
            const osg::Matrixd toClip
                = view.mRelativeView * (pass.mProjection.has_value() ? *pass.mProjection : view.mProjection);
            for (const osg::Vec4f& bound : view.mActorBounds)
            {
                const double radius = bound.w();
                if (!(radius >= 0.0) || !bound.valid())
                {
                    areas.assign(1, whole);
                    return;
                }
                const osg::Vec4d centre = osg::Vec4d(bound.x(), bound.y(), bound.z(), 1.0) * toClip;
                const osg::Vec3d slope(toClip(0, 3), toClip(1, 3), toClip(2, 3));
                // The sphere must lie wholly in front of the projection.
                const double lowest = centre.w() - radius * slope.length();
                if (!(lowest > 1e-6))
                {
                    areas.assign(1, whole);
                    return;
                }
                // Eye planes tangent to the sphere bound each axis.
                const auto extent = [&](int axis) {
                    const osg::Vec3d row(toClip(0, axis), toClip(1, axis), toClip(2, axis));
                    const double squared = radius * radius;
                    const double a = centre.w() * centre.w() - squared * slope.length2();
                    const double b = centre[axis] * centre.w() - squared * (row * slope);
                    const double c = centre[axis] * centre[axis] - squared * row.length2();
                    const double root = std::sqrt(std::max(b * b - a * c, 0.0));
                    return std::pair((b - root) / a, (b + root) / a);
                };
                const auto [lowX, highX] = extent(0);
                const auto [lowY, highY] = extent(1);
                // The pass flips rows: NDC y up is row zero.
                const double left = (lowX + 1.0) * 0.5 * pass.mWidth;
                const double right = (highX + 1.0) * 0.5 * pass.mWidth;
                const double top = (1.0 - highY) * 0.5 * pass.mHeight;
                const double bottom = (1.0 - lowY) * 0.5 * pass.mHeight;
                // Covers rounding and the receivers' two-texel gather.
                constexpr double pad = 2.0;
                const auto edge = [](double value, std::uint32_t size) {
                    return static_cast<std::int32_t>(std::clamp(value, 0.0, static_cast<double>(size)));
                };
                const std::int32_t x0 = edge(std::floor(left - pad), pass.mWidth);
                const std::int32_t y0 = edge(std::floor(top - pad), pass.mHeight);
                const std::int32_t x1 = edge(std::ceil(right + pad), pass.mWidth);
                const std::int32_t y1 = edge(std::ceil(bottom + pad), pass.mHeight);
                if (x1 > x0 && y1 > y0)
                    areas.push_back({ { pass.mX + x0, pass.mY + y0 },
                        { static_cast<std::uint32_t>(x1 - x0), static_cast<std::uint32_t>(y1 - y0) } });
            }
        };
        // Each round redraws every range; join areas while cheaper.
        const auto joinAreas = [&](const ViewRecord& view) {
            const auto join = [](const VkRect2D& a, const VkRect2D& b) {
                const std::int32_t x0 = std::min(a.offset.x, b.offset.x);
                const std::int32_t y0 = std::min(a.offset.y, b.offset.y);
                const std::int32_t x1 = std::max(a.offset.x + static_cast<std::int32_t>(a.extent.width),
                    b.offset.x + static_cast<std::int32_t>(b.extent.width));
                const std::int32_t y1 = std::max(a.offset.y + static_cast<std::int32_t>(a.extent.height),
                    b.offset.y + static_cast<std::int32_t>(b.extent.height));
                return VkRect2D{ { x0, y0 },
                    { static_cast<std::uint32_t>(x1 - x0), static_cast<std::uint32_t>(y1 - y0) } };
            };
            const auto size
                = [](const VkRect2D& rect) { return std::int64_t{ rect.extent.width } * rect.extent.height; };
            if (areas.size() < 2)
                return;
            // Many actors first gather into a coarse grid.
            constexpr std::size_t grid = 4;
            if (areas.size() > grid * grid)
            {
                VkRect2D bounds = areas.front();
                for (const VkRect2D& area : areas)
                    bounds = join(bounds, area);
                const auto cell
                    = [](std::int32_t offset, std::uint32_t extent, std::int32_t origin, std::uint32_t span) {
                          const std::int64_t centre = offset - origin + std::int64_t{ extent } / 2;
                          return std::min(grid - 1, static_cast<std::size_t>(centre * std::int64_t{ grid } / span));
                      };
                std::array<std::optional<VkRect2D>, grid * grid> cells;
                for (const VkRect2D& area : areas)
                {
                    std::optional<VkRect2D>& joined
                        = cells[cell(area.offset.y, area.extent.height, bounds.offset.y, bounds.extent.height) * grid
                            + cell(area.offset.x, area.extent.width, bounds.offset.x, bounds.extent.width)];
                    joined = joined.has_value() ? join(*joined, area) : area;
                }
                areas.clear();
                for (const std::optional<VkRect2D>& joined : cells)
                    if (joined.has_value())
                        areas.push_back(*joined);
            }
            // Each round reruns the view's static blocker triangles.
            thread_local std::vector<bool> blocking;
            blocking.assign(mBuckets.size(), false);
            for (const PreparedRange& range : ranges)
                if (range.mSource == DrawSource::Static && range.mBucket < blocking.size())
                    blocking[range.mBucket] = true;
            std::int64_t triangles = 0;
            for (const ViewRecord::ChunkRef& reference : view.mChunks)
            {
                if (reference.mSlot >= mChunks.size() || mChunks[reference.mSlot].mGeneration != reference.mGeneration)
                    continue;
                for (const auto& [id, count] : mChunks[reference.mSlot].mBatchCounts)
                    if (id < mBatches.size() && mBatches[id].mBucket < blocking.size() && blocking[mBatches[id].mBucket]
                        && mBatches[id].mMesh < mMeshes.size())
                        triangles += std::int64_t{ mMeshes[mBatches[id].mMesh].mIndexCount } / 3 * count;
            }
            // A triangle costs about as much as these texels.
            constexpr std::int64_t texelsPerTriangle = 8;
            const std::int64_t roundTexels = triangles * texelsPerTriangle;
            constexpr std::size_t maxRounds = 8;
            while (areas.size() > 1)
            {
                std::size_t first = 0;
                std::size_t second = 0;
                std::int64_t best = std::numeric_limits<std::int64_t>::max();
                for (std::size_t i = 0; i < areas.size(); ++i)
                    for (std::size_t j = i + 1; j < areas.size(); ++j)
                    {
                        const std::int64_t growth = size(join(areas[i], areas[j])) - size(areas[i]) - size(areas[j]);
                        if (growth < best)
                        {
                            best = growth;
                            first = i;
                            second = j;
                        }
                    }
                if (best >= roundTexels && areas.size() <= maxRounds)
                    break;
                areas[first] = join(areas[first], areas[second]);
                areas.erase(areas.begin() + static_cast<std::ptrdiff_t>(second));
            }
        };
        bool blockerAreas = false;
        bool chunkSwaps = true;
        unsigned int frame = 0;
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            const osg::Camera* const camera = pass.mCamera != nullptr ? pass.mCamera : mPrepassCamera;
            const auto record = mViews.find(ViewKey(mDispatchFrame, camera));
            if (record == mViews.end() || !record->second.mDispatched)
                return false;
            frame = mDispatchFrame;
            viewIndex = record->second.mViewIndex;
            chunkSwaps = record->second.mChunkSwaps;
            if (pass.mSunBlockers)
            {
                actorAreas(record->second);
                blockerAreas = true;
            }
            // Passes after the main keep its slice.
            if (!pass.mSkyOnly
                && (pass.mPhase == Clockwork::DrawPhase::All || pass.mPhase == Clockwork::DrawPhase::BeforeResolve
                    || prepass || pass.mReflectionProbe))
                vk.writeUniforms(pass, record->second);
            if (pass.mReflectionProbe)
                ranges = vk.mReflectionRanges;
            else
            {
                bool kept = false;
                if (vk.mBlendPrepared && vk.mBlendFrame == mDispatchFrame && drawView == 0
                    && pass.mPhase == Clockwork::DrawPhase::AfterResolve
                    && pass.mLayerPart == Clockwork::LayerPart::Whole)
                {
                    ranges.swap(vk.mBlendRanges);
                    vk.mBlendPrepared = false;
                }
                else
                    collectRanges(viewIndex, pass, ranges, &kept);
                // Blends after the composite read its slots.
                if (pass.mLayerPart == Clockwork::LayerPart::Before)
                    vk.mLayerKeep = kept;
            }
            if (blockerAreas)
                joinAreas(record->second);
        }
        // Indoors only actors cast; static records never hold one.
        if (casting && !pass.mSunBlockers && pass.mSunBlockerMargin > 0.f)
            std::erase_if(ranges, [](const PreparedRange& range) { return range.mSource == DrawSource::Static; });
        if (casting)
            mCastersRecorded.store(!ranges.empty(), std::memory_order_relaxed);
        // Blocker shaders drop actors; skip ranges holding only them.
        const auto isStatic = [](const PreparedRange& range) { return range.mSource == DrawSource::Static; };
        if (pass.mSunBlockers && std::any_of(ranges.begin(), ranges.end(), isStatic))
            std::erase_if(ranges, [&](const PreparedRange& range) {
                return range.mSource != DrawSource::Static && vk.actorsOnly(viewIndex, range.mBucket, range.mSource);
            });
        if (complete != nullptr)
            *complete = true;
        SlotDraw* tally = nullptr;
        if (pass.mShadowSlot.has_value() && *pass.mShadowSlot < mSlotDraws.size()
            && pass.mShadowPass < mSlotDraws[*pass.mShadowSlot].size())
        {
            tally = &mSlotDraws[*pass.mShadowSlot][pass.mShadowPass];
            tally->mRecorded = true;
            tally->mRanges = static_cast<std::uint32_t>(ranges.size());
        }
        if (ranges.empty() || (blockerAreas && areas.empty()))
            return true;
        const VkCommandBuffer commands = vk.mDevice.mRing->commands();
        const VkPipelineLayout layout = vk.mDevice.mLayouts->pipeline();
        vkCmdBindDescriptorSets(
            commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &vk.mFrameSets[drawView], 0, nullptr);
        vk.mDevice.mSet->update();
        const VkDescriptorSet images = vk.mDevice.mSet->handle();
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 1, 1, &images, 0, nullptr);
        const bool dynamicFrontFace = vk.mDevice.mDevice->caps().mDynamicFrontFace;
        bool boundClockwise = pass.mMirrored;
        if (dynamicFrontFace)
            vk.mDevice.mDevice->setFrontFace(
                commands, pass.mMirrored ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE);

        const std::array<VkBuffer, 2> streams{ vk.mVertex.mBuffer, vk.mVisible.mBuffer };
        constexpr std::array<VkDeviceSize, 2> offsets{ 0, 0 };
        vkCmdBindVertexBuffers(commands, 0, static_cast<std::uint32_t>(streams.size()), streams.data(), offsets.data());
        vkCmdBindIndexBuffer(commands, vk.mIndex.mBuffer, 0, VK_INDEX_TYPE_UINT32);

        // Set 0 and the streams switch together.
        DrawSource bound = DrawSource::Static;
        bool streamBound = false;
        const auto bindStreams = [&](DrawSource source) {
            if (source == bound)
                return;
            bound = source;
            const bool dynamic = source != DrawSource::Static;
            const VkBuffer vertices
                = source == DrawSource::Mutable ? vk.mMutableVertices[vk.mMutableSlot].mBuffer : vk.mVertex.mBuffer;
            const VkBuffer slots = dynamic ? vk.mDynamicVisible.mBuffer : vk.mVisible.mBuffer;
            const std::array<VkBuffer, 2> sourceStreams{ vertices, slots };
            vkCmdBindVertexBuffers(
                commands, 0, static_cast<std::uint32_t>(sourceStreams.size()), sourceStreams.data(), offsets.data());
            const VkBuffer indices
                = source == DrawSource::Mutable ? vk.mMutableIndices[vk.mMutableSlot].mBuffer : vk.mIndex.mBuffer;
            vkCmdBindIndexBuffer(commands, indices, 0, VK_INDEX_TYPE_UINT32);
            const VkDescriptorSet set = dynamic ? vk.mDynamicSets[drawView] : vk.mFrameSets[drawView];
            vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);
        };

        // Scene root values back every block.
        const osg::StateSet* const root = mLightManager == nullptr ? nullptr : mLightManager->getStateSet();
        const bool transparentDepth = pass.mPhase == Clockwork::DrawPhase::TransparentDepth;
        osg::ref_ptr<osg::Program> depthProgram;
        if (pass.mPrecipitation || transparentDepth)
        {
            // The roof map draws leaves on even texels only.
            Shader::ShaderManager::DefineMap defines;
            if (pass.mPrecipitation)
                defines["roofMap"] = "1";
            depthProgram = mShaderManager.getProgram("depthclipped", defines, nullptr, {},
                Shader::ProgramCapability::Instanced | Shader::ProgramCapability::ArrayMaterial);
        }
        thread_local std::vector<bool> written;
        written.assign(vk.mRecordCount, false);
        // Casters share one record per alpha rule.
        std::array<bool, 4> castingWritten{};
        const std::size_t records = Clockwork::recordView(pass);
        VkPipeline boundPipeline = VK_NULL_HANDLE;
        std::optional<std::pair<std::uint32_t, std::uint32_t>> boundTests;
        VkDeviceSize boundRecord = std::numeric_limits<VkDeviceSize>::max();
        bool boundTransparent = false;
        const Clockwork::PipelineMode mode = pass.mScene.mPipelines;
        // Held commands count in the colour phases.
        const bool colourPhase
            = !prepass && !casting && !transparentDepth && pass.mPhase != Clockwork::DrawPhase::Distortion;
        // Every draw reads its water side from push constants.
        std::int32_t pushedSide = -1;
        const auto pushSide = [&](std::int32_t side) {
            const LayerParams params{ vk.mLayerSlots.mAddress, vk.mLayerWidth, vk.mLayerWidth * vk.mLayerHeight, side,
                vk.mLayerCount, std::min(vk.mLayerComposites, sLayerBlockSets - 1),
                static_cast<std::uint32_t>(pass.mSamples) };
            vkCmdPushConstants(commands, layout, sPushStages, 0, sizeof(params), &params);
            pushedSide = side;
        };
        // Full diagnostics mark each bucket draw.
        Vulkan::Breadcrumbs* const breadcrumbs = vk.mDevice.mDevice->breadcrumbs();
        // Ranges with equal inputs share their derived draw state.
        struct DrawnState
        {
            const osg::StateSet* mStateSet = nullptr;
            const osg::Program* mProgram = nullptr;
            Id mBucket = sInvalid;
            FadePhase mFade = FadePhase::None;
            LayerRound mLayer = LayerRound::None;
            std::uint8_t mWaterSide = 0;
            DrawSource mSource = DrawSource::Static;
            FadeSplit mSplit = FadeSplit::Whole;
            bool mPrepassed = false;
            bool mLocalSlots = true;
            bool mLocalWorld = true;
            bool mEffect = false;
            bool mFront = false;
            bool mStream = false;
            Vk::RangeVerdict mVerdict = Vk::RangeVerdict::Skip;
            Vk::RangeKey mDrawn;
            VkPipeline mPipeline = VK_NULL_HANDLE;
            VkPipeline mSteady = VK_NULL_HANDLE;
            Clockwork::DepthRange mDepth;
            /// The bucket's previous state, plus one.
            std::uint32_t mNext = 0;
        };
        // One frame's sun cascades share keys, so states carry over.
        thread_local std::array<std::vector<DrawnState>, 3> stateSets;
        thread_local std::array<std::vector<std::uint32_t>, 3> latestSets;
        using Signature = std::tuple<std::uint64_t, unsigned int, std::uint64_t, VkFormat, float, float, bool, bool,
            bool, VkSampleCountFlagBits>;
        thread_local std::array<std::optional<Signature>, 3> signatures;
        const bool carries
            = mode == Clockwork::PipelineMode::Async && pass.mShadowMap.has_value() && depthProgram == nullptr;
        const std::size_t stateSet = !carries ? 0 : pass.mSunBlockers ? 2 : 1;
        const Signature signature(vk.mGeneration, frame, vk.mDevice.mRing->submitted(), pass.mDepthFormat,
            pass.mCasting.mOffsetFactor, pass.mCasting.mOffsetUnits, pass.mCasting.mFrontFaceCulling,
            pass.mCasting.mClamp, pass.mMirrored, pass.mSamples);
        std::vector<DrawnState>& states = stateSets[stateSet];
        std::vector<std::uint32_t>& latest = latestSets[stateSet];
        const Clockwork::CompileSite site(!casting ? "draw"
                : pass.mShadowMap.has_value()      ? "draw cascade"
                : pass.mShadowSlot.has_value()     ? "draw slot"
                : pass.mWorldFace.has_value()      ? "draw world"
                                                   : "draw far");
        if (stateSet == 0 || signatures[stateSet] != signature)
        {
            states.clear();
            latest.assign(latest.size(), 0);
            signatures[stateSet] = signature;
        }
        VkViewport boundViewport{};
        bool viewportSet = false;
        // The kept round's depth composite follows its front blends.
        std::size_t late = ranges.size() + 1;
        if (pass.mLayerPart == Clockwork::LayerPart::After && std::exchange(vk.mLayerDepthLate, false))
            late = static_cast<std::size_t>(std::find_if(ranges.begin(), ranges.end(), [](const PreparedRange& range) {
                return !range.mFront;
            }) - ranges.begin());
        const auto composeLate = [&] {
            const VkViewport viewport{ static_cast<float>(pass.mX),
                static_cast<float>(pass.mY + static_cast<std::int32_t>(pass.mHeight)), static_cast<float>(pass.mWidth),
                -static_cast<float>(pass.mHeight), 0.f, 1.f };
            vkCmdSetViewport(commands, 0, 1, &viewport);
            vk.composeDraw(pass, true, false, true, vk.mLayerDepthBounds);
            boundPipeline = VK_NULL_HANDLE;
            boundTests.reset();
            pushedSide = -1;
            viewportSet = false;
        };
        // Zero depth fails every blocker where no caster stands.
        const bool marking = blockerAreas && mode != Clockwork::PipelineMode::Probe && vk.mBlockerMark != VK_NULL_HANDLE
            && vk.mMarkFormat == static_cast<std::uint32_t>(pass.mDepthFormat)
            && pass.mColourFormat == VK_FORMAT_UNDEFINED;
        const auto mark = [&] {
            const VkViewport viewport{ static_cast<float>(pass.mX), static_cast<float>(pass.mY),
                static_cast<float>(pass.mWidth), static_cast<float>(pass.mHeight), 0.f, 0.f };
            vkCmdSetViewport(commands, 0, 1, &viewport);
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.mBlockerMark);
            vkCmdDraw(commands, 3, 1, 0, 0);
            boundPipeline = VK_NULL_HANDLE;
            boundTests.reset();
            viewportSet = false;
        };
        // Blocker passes draw every range once per actor area.
        const std::size_t rounds = blockerAreas ? areas.size() : 1;
        for (std::size_t step = 0; step < rounds * ranges.size(); ++step)
        {
            const PreparedRange& range = ranges[step % ranges.size()];
            const auto dropTerrain = [&] {
                if (drawView == 0 && !pass.mReflectionProbe && !casting && range.mBucket < vk.mTerrainPairs.size()
                    && vk.mTerrainPairs[range.mBucket])
                    vk.dropTerrainPair();
            };
            if (blockerAreas && step % ranges.size() == 0)
            {
                vkCmdSetScissor(commands, 0, 1, &areas[step / ranges.size()]);
                if (marking)
                    mark();
            }
            if (static_cast<std::size_t>(&range - ranges.data()) == late)
                composeLate();
            const bool prepassed = range.mBucket < vk.mPrepassed.size() && vk.mPrepassed[range.mBucket];
            const auto same = [&](const DrawnState& state) {
                return state.mBucket == range.mBucket && state.mStateSet == range.mStateSet
                    && state.mProgram == range.mProgram && state.mFade == range.mFade && state.mLayer == range.mLayer
                    && state.mWaterSide == range.mWaterSide && state.mSource == range.mSource
                    && state.mSplit == range.mSplit && state.mPrepassed == prepassed
                    && state.mLocalSlots == range.mLocalSlots && state.mLocalWorld == range.mLocalWorld
                    && state.mEffect == range.mEffect && state.mFront == range.mFront
                    && state.mStream == (range.mStream != sInvalid);
            };
            if (range.mBucket >= latest.size())
                latest.resize(range.mBucket + 1, 0);
            // A bucket's states chain back from its newest.
            std::uint32_t link = latest[range.mBucket];
            while (link != 0 && !same(states[link - 1]))
                link = states[link - 1].mNext;
            if (link == 0)
            {
                DrawnState state;
                state.mStateSet = range.mStateSet;
                state.mProgram = range.mProgram;
                state.mBucket = range.mBucket;
                state.mFade = range.mFade;
                state.mLayer = range.mLayer;
                state.mWaterSide = range.mWaterSide;
                state.mSource = range.mSource;
                state.mSplit = range.mSplit;
                state.mPrepassed = prepassed;
                state.mLocalSlots = range.mLocalSlots;
                state.mLocalWorld = range.mLocalWorld;
                state.mEffect = range.mEffect;
                state.mFront = range.mFront;
                state.mStream = range.mStream != sInvalid;
                const std::uint16_t layer = range.mBucket < vk.mLayerKinds.size() ? vk.mLayerKinds[range.mBucket] : 0;
                state.mVerdict = vk.rangeKey(*this, pass, range, depthProgram.get(), prepassed, layer, state.mDrawn);
                if (!casting)
                    state.mDepth = Clockwork::depthRange(*range.mStateSet);
                state.mNext = latest[range.mBucket];
                states.push_back(std::move(state));
                link = static_cast<std::uint32_t>(states.size());
                latest[range.mBucket] = link;
            }
            DrawnState& state = states[link - 1];
            Vk::RangeKey& drawn = state.mDrawn;
            const Vk::RangeVerdict verdict = state.mVerdict;
            if (verdict != Vk::RangeVerdict::Draw)
            {
                if (verdict == Vk::RangeVerdict::NoTwin)
                {
                    ++vk.mSkippedProgram;
                    if (complete != nullptr)
                        *complete = false;
                    dropTerrain();
                }
                continue;
            }
            Clockwork::PipelineKey& key = drawn.mKey;
            const std::shared_ptr<const Shader::SpirvProgram>& program = drawn.mProgram;
            VkPipeline pipeline = VK_NULL_HANDLE;
            // Gameplay draws the full key over unprepared trimmed ones.
            const bool optional = (!key.mLocalSlots || !key.mLocalWorld) && !Clockwork::CompileScope::allowed();
            const auto trimmed = [&] {
                return optional ? vk.mGraphics->find(key, program.get()) : vk.mGraphics->request(key, program);
            };
            if (mode == Clockwork::PipelineMode::Build)
            {
                pipeline = state.mPipeline;
                if (pipeline == VK_NULL_HANDLE && !key.mLocalWorld)
                {
                    pipeline = trimmed();
                    if (pipeline == VK_NULL_HANDLE)
                        key.mLocalWorld = true;
                }
                if (pipeline == VK_NULL_HANDLE && !key.mLocalSlots)
                {
                    pipeline = trimmed();
                    if (pipeline == VK_NULL_HANDLE)
                        key.mLocalSlots = true;
                }
                if (pipeline == VK_NULL_HANDLE)
                    pipeline = vk.mGraphics->get(key, program);
                state.mPipeline = pipeline;
                if (pipeline == VK_NULL_HANDLE)
                {
                    ++vk.mSkippedProgram;
                    if (complete != nullptr)
                        *complete = false;
                    dropTerrain();
                    continue;
                }
                // Game frames after it keep drawing the bucket.
                if (drawView == 0 && !pass.mReflectionProbe)
                    vk.admit(range.mBucket, pipeline, drawn);
            }
            else
            {
                pipeline = state.mPipeline != VK_NULL_HANDLE ? state.mPipeline
                    : !key.mLocalSlots || !key.mLocalWorld   ? trimmed()
                                                             : vk.mGraphics->request(key, program);
                const bool fallback = mode != Clockwork::PipelineMode::Defer || drawView == 0;
                if (pipeline == VK_NULL_HANDLE && !key.mLocalWorld && fallback)
                {
                    key.mLocalWorld = true;
                    pipeline = !key.mLocalSlots ? trimmed() : vk.mGraphics->request(key, program);
                }
                if (pipeline == VK_NULL_HANDLE && !key.mLocalSlots && fallback)
                {
                    key.mLocalSlots = true;
                    pipeline = vk.mGraphics->request(key, program);
                }
                state.mPipeline = pipeline;
                if (mode == Clockwork::PipelineMode::Probe)
                {
                    if (pipeline == VK_NULL_HANDLE)
                    {
                        ++vk.mMissed;
                        if (complete != nullptr)
                            *complete = false;
                    }
                    dropTerrain();
                    continue;
                }
                if (mode == Clockwork::PipelineMode::Defer)
                {
                    if (pipeline == VK_NULL_HANDLE)
                        ++vk.mMissed;
                    pipeline = VK_NULL_HANDLE;
                }
                else if (drawView == 0 && !pass.mReflectionProbe)
                {
                    if (!vk.admit(range.mBucket, pipeline, drawn))
                    {
                        // A skipped draw fades the bucket in later.
                        if (range.mBucket < vk.mHeldFade.size() && vk.mHeldFade[range.mBucket] == 0)
                            vk.mHeldFade[range.mBucket] = 1;
                        if (colourPhase)
                            vk.mHeldCommands += range.mCount;
                        pipeline = VK_NULL_HANDLE;
                    }
                }
                else if (pipeline == VK_NULL_HANDLE)
                    ++vk.mHeldViews;
                if (pipeline == VK_NULL_HANDLE)
                {
                    if (complete != nullptr)
                        *complete = false;
                    // The main pass then queues its equal keys.
                    if (prepass && pass.mReceiver == 0 && range.mBucket < vk.mPrepassed.size())
                        vk.mPrepassed[range.mBucket] = true;
                    dropTerrain();
                    continue;
                }
            }
            if (!chunkSwaps && drawn.mSwapHoles)
            {
                if (state.mSteady == VK_NULL_HANDLE)
                {
                    Clockwork::PipelineKey steady = key;
                    steady.mFadeHoles = false;
                    state.mSteady = mode == Clockwork::PipelineMode::Build ? vk.mGraphics->get(steady, program)
                        : Clockwork::CompileScope::allowed()               ? vk.mGraphics->request(steady, program)
                                                                           : vk.mGraphics->find(steady, program.get());
                }
                if (state.mSteady != VK_NULL_HANDLE)
                    pipeline = state.mSteady;
            }
            const Clockwork::DepthRange depth = state.mDepth;
            // On-demand views keep GL's row order.
            const VkViewport viewport = pass.mViewSlice.has_value()
                ? VkViewport{ static_cast<float>(pass.mX), static_cast<float>(pass.mY), static_cast<float>(pass.mWidth),
                      static_cast<float>(pass.mHeight), depth.mMin, depth.mMax }
                : VkViewport{ static_cast<float>(pass.mX),
                      static_cast<float>(pass.mY + static_cast<std::int32_t>(pass.mHeight)),
                      static_cast<float>(pass.mWidth), -static_cast<float>(pass.mHeight), depth.mMin, depth.mMax };
            if (!viewportSet || std::memcmp(&viewport, &boundViewport, sizeof(viewport)) != 0)
            {
                vkCmdSetViewport(commands, 0, 1, &viewport);
                boundViewport = viewport;
                viewportSet = true;
            }
            const std::size_t slot = casting ? castingRecord(range.mCasting) : range.mBucket;
            // A failed bucket grow leaves this range no record.
            if (slot >= vk.mRecordCount)
            {
                dropTerrain();
                continue;
            }
            const VkDeviceSize record = vk.recordBase(records) + VkDeviceSize{ slot } * Clockwork::sRecordBytes;
            const bool done = casting ? castingWritten[slot] : written[range.mBucket];
            if (vk.mBucket.mMapped != nullptr && slot < vk.mRecordCount && !done)
            {
                if (casting)
                    castingWritten[slot] = true;
                else
                    written[range.mBucket] = true;
                std::byte* const bytes = static_cast<std::byte*>(vk.mBucket.mMapped) + record;
                std::memset(bytes, 0, Clockwork::sRecordBytes);
                const Clockwork::BlockLayout& blocks = vk.blocks(*program);
                Clockwork::writeBlocks(
                    blocks, *range.mStateSet, root, std::span<std::byte>(bytes, Clockwork::sRecordBytes));
                if (pass.mHasDepthSpace)
                    for (const Clockwork::BlockMember& member : blocks)
                        if (member.mName == "depthSpaceMatrix")
                        {
                            assert(member.mBytes == sizeof(float) * 16);
                            std::memcpy(bytes + member.mOffset, pass.mDepthSpace.ptr(), sizeof(float) * 16);
                        }
                if (casting)
                    writeCasting(blocks, range.mCasting, std::span<std::byte>(bytes, Clockwork::sRecordBytes));
            }
            if (pipeline != boundPipeline)
            {
                boundPipeline = pipeline;
                vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
            }
            const std::pair tests{ key.mCullMode, key.mDepthCompare };
            if (key.mDynamicTests && boundTests != tests)
            {
                boundTests = tests;
                vk.mDevice.mDevice->setDrawTests(commands, key.mCullMode, static_cast<VkCompareOp>(key.mDepthCompare));
            }
            if (dynamicFrontFace && drawn.mClockwise != boundClockwise)
            {
                boundClockwise = drawn.mClockwise;
                vk.mDevice.mDevice->setFrontFace(
                    commands, boundClockwise ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE);
            }
            // Terrain layers land on the prepass surface; fading actors don't.
            const bool transparent = (key.mBlend && key.mDestinationFactor != VK_BLEND_FACTOR_ZERO
                                         && key.mDepthCompare != VK_COMPARE_OP_EQUAL)
                || range.mFade != FadePhase::None;
            if (record != boundRecord || transparent != boundTransparent)
            {
                // Only the record changed: rebind just its blocks.
                const bool recordOnly
                    = boundRecord != std::numeric_limits<VkDeviceSize>::max() && transparent == boundTransparent;
                boundRecord = record;
                boundTransparent = transparent;
                vk.bindDraw(record, pass, transparent, recordOnly);
            }
            bindStreams(range.mSource);
            // Layer rounds and crossing blends keep one side.
            std::int32_t side = range.mWaterSide;
            if (range.mLayer != LayerRound::None)
                side = range.mLayer == LayerRound::Far ? 1 : range.mLayer == LayerRound::Near ? 2 : 0;
            if (side != pushedSide || (streamBound && range.mStream == sInvalid))
                pushSide(side);
            if (range.mLayer != LayerRound::None && (vk.mLayerKinds[range.mBucket] & 8) != 0)
                vk.mLayerDepth = true;
            if (range.mLayer != LayerRound::None && (vk.mLayerKinds[range.mBucket] & 7) == 4)
                vk.mLayerTint = true;
            const Vk::Arena& arena = range.mSource == DrawSource::Static ? vk.mCommand : vk.mDynamicCommand;
            const VkBuffer buffer = arena.mBuffer;
            if (breadcrumbs != nullptr)
                breadcrumbs->markDraw(
                    commands, range.mBucket, program->mTemplate, range.mCount, range.mSource != DrawSource::Static);
            VkDeviceSize offset = VkDeviceSize{ range.mOffset } * sizeof(GpuCommand);
            const bool streamed = range.mStream != sInvalid;
            if (streamed || streamBound)
            {
                const VkBuffer indices = streamed          ? vk.mOrderedStreams[vk.mSlotIndex].mBuffer
                    : range.mSource == DrawSource::Mutable ? vk.mMutableIndices[vk.mMutableSlot].mBuffer
                                                           : vk.mIndex.mBuffer;
                vkCmdBindIndexBuffer(commands, indices, 0, VK_INDEX_TYPE_UINT32);
                streamBound = streamed;
            }
            if (streamed)
            {
                const Vk::Arena& stream = vk.mOrderedStreams[vk.mSlotIndex];
                const std::array<VkDeviceAddress, 2> addresses{ vk.mVertex.mAddress,
                    stream.mAddress + range.mReferences };
                vkCmdPushConstants(commands, layout, sPushStages, 0, sizeof(addresses), addresses.data());
                vkCmdDrawIndexedIndirect(commands, stream.mBuffer, range.mStream, 1, sizeof(GpuCommand));
            }
            // An empty bucket's count is zero.
            else if (range.mGate != sInvalid && vk.mDevice.mDevice->caps().mCountedDraws)
            {
                if (range.mSlab)
                    offset += VkDeviceSize{ vk.mSlabCompact - vk.mSlabCommand } * sizeof(GpuCommand);
                else if (range.mPacked && vk.mPackCurrent)
                {
                    const bool fading = range.mSplit == FadeSplit::Fading;
                    offset += VkDeviceSize{ fading ? vk.mFadeCompact - vk.mFadeCommand : vk.mCompactCommand }
                        * sizeof(GpuCommand);
                }
                std::uint32_t limit = range.mCount;
                // anv generates 4 to 99 in place; gate caps draws.
                if (vk.mDevice.mDevice->caps().mRingDraws && limit >= 4 && limit < 100)
                    limit = static_cast<std::uint32_t>(
                        std::clamp<VkDeviceSize>((arena.mCapacity - offset) / sizeof(GpuCommand), limit, 100));
                vkCmdDrawIndexedIndirectCount(commands, buffer, offset, buffer,
                    VkDeviceSize{ range.mGate } * sizeof(GpuCommand), limit, sizeof(GpuCommand));
            }
            else
                vkCmdDrawIndexedIndirect(commands, buffer, offset, range.mCount, sizeof(GpuCommand));
            ++vk.mDraws;
            if (prepass && pass.mReceiver == 0 && range.mBucket < vk.mPrepassed.size())
                vk.mPrepassed[range.mBucket] = true;
            if (tally != nullptr)
                tally->mCommands += range.mCount;
        }
        if (late == ranges.size())
            composeLate();
        if (blockerAreas)
            vkCmdSetScissor(commands, 0, 1, &whole);
        return true;
    }

    bool GpuScene::probeReflection(
        const Clockwork::DrawPass& pass, const Vulkan::ImageHandle& depth, const Vulkan::ImageHandle* colour)
    {
        if (mVk == nullptr || !isEnabled() || pass.mScene.mWireframe || depth.mImage == VK_NULL_HANDLE)
            return false;
        CLOCKWORK_SCOPE("clockwork.reflection.probe");
        Vk& vk = *mVk;
        vk.mReflectionReady = false;
        vk.mReflectionRanges.clear();
        if (!vk.mRunnable[Vk::StageReflection])
            return false;
        std::uint32_t view = 0;
        thread_local std::vector<PreparedRange> ranges;
        for (const Clockwork::DrawPhase phase :
            { Clockwork::DrawPhase::All, Clockwork::DrawPhase::FirstPerson, Clockwork::DrawPhase::Distortion })
        {
            Clockwork::DrawPass reader = pass;
            reader.mPhase = phase;
            reader.mSamples = depth.mSamples;
            {
                const std::lock_guard<std::mutex> lock(mMutex);
                const osg::Camera* const camera = pass.mCamera != nullptr ? pass.mCamera : mPrepassCamera;
                const auto record = mViews.find(ViewKey(mDispatchFrame, camera));
                if (record == mViews.end() || !record->second.mDispatched)
                    return false;
                view = record->second.mViewIndex;
                collectRanges(view, reader, ranges);
            }
            for (const PreparedRange& range : ranges)
            {
                const auto program = vk.twin(*this, *range.mProgram);
                if (program == nullptr)
                    return false;
                const Clockwork::PipelineKey key
                    = Clockwork::pipelineKey(*range.mStateSet, *program, VK_FORMAT_UNDEFINED, depth.mFormat);
                const bool nearer
                    = key.mDepthCompare == VK_COMPARE_OP_GREATER || key.mDepthCompare == VK_COMPARE_OP_GREATER_OR_EQUAL;
                if (phase == Clockwork::DrawPhase::All && key.mDepthWrite
                    && (!key.mDepthTest || (!nearer && key.mDepthCompare != VK_COMPARE_OP_EQUAL)))
                    return false;
                if (!vk.reads(*program, Vulkan::Bindings::sPassReflection))
                    continue;
                if (phase != Clockwork::DrawPhase::All || program->mTemplate != "compatibility/water"
                    || range.mSource != DrawSource::Dynamic || range.mFade != FadePhase::None
                    || range.mLayer != LayerRound::None || !key.mDepthTest || !nearer
                    || range.mBucket >= vk.mRecordCount || vk.mBucket.mMapped == nullptr
                    || view >= vk.mOrderedItems.size() || view >= vk.mDynamicSpans.size())
                    return false;
                const auto [check, inserted] = vk.mProbeDepth.try_emplace(program.get(), false);
                if (inserted)
                    check->second = keepsFragmentDepth(program->mFragment)
                        && !Clockwork::readsBinding(program->mVertex, 2, Vulkan::Bindings::sPassReflection)
                        && !Clockwork::readsBinding(program->mVertex, 2, Vulkan::Bindings::sPassOpaqueColor)
                        && !Clockwork::readsBinding(program->mVertex, 2, Vulkan::Bindings::sPassOpaqueDepth);
                if (!check->second)
                    return false;
                const auto& items = vk.mOrderedItems[view];
                for (std::uint32_t offset = 0; offset < range.mCount; ++offset)
                    if (std::none_of(items.begin(), items.end(), [&](const OrderedItem& item) {
                            return item.mSide == WaterSide::Surface && item.mSource == DrawSource::Dynamic
                                && item.mBucket == range.mBucket && item.mCommand == range.mOffset + offset;
                        }))
                        return false;
                vk.mReflectionRanges.push_back(range);
            }
        }
        if (vk.mReflectionRanges.empty())
            return false;
        const Vulkan::Device& device = *vk.mDevice.mDevice;
        if (vk.mReflectionQueries == VK_NULL_HANDLE)
        {
            VkQueryPoolCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
            info.queryType = VK_QUERY_TYPE_OCCLUSION;
            info.queryCount = Vulkan::sFramesInFlight;
            if (vkCreateQueryPool(device.handle(), &info, nullptr, &vk.mReflectionQueries) != VK_SUCCESS)
                return false;
        }
        Vk::Arena& samples = vk.mReflectionSamples[vk.mSlotIndex];
        if (!vk.grow(samples, 8, 8, false))
            return false;
        Vulkan::FrameRing& ring = *vk.mDevice.mRing;
        const auto slot = static_cast<std::uint32_t>(vk.mSlotIndex);
        vkCmdResetQueryPool(ring.commands(), vk.mReflectionQueries, slot, 1);
        Clockwork::DrawPass probe = pass;
        probe.mPhase = Clockwork::DrawPhase::AfterResolve;
        probe.mReflectionProbe = true;
        ring.beginTimestamp("gpu.reflection.query");
        vk.mReflectionReady = Clockwork::drawPrepass(device.commands(), ring.commands(), *this, depth,
            { depth.mWidth, depth.mHeight }, probe, false, colour, vk.mReflectionQueries, slot);
        ring.endTimestamp();
        return vk.mReflectionReady;
    }

    void GpuScene::suppressReflection(const osg::Camera* camera)
    {
        if (mVk == nullptr || !std::exchange(mVk->mReflectionReady, false))
            return;
        Vk& vk = *mVk;
        std::uint32_t view = 0;
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            const auto record = mViews.find(ViewKey(mDispatchFrame, camera));
            if (camera == nullptr || camera == mPrepassCamera || record == mViews.end() || !record->second.mDispatched)
                return;
            view = record->second.mViewIndex;
        }
        if (view >= vk.mOrderedSpans.size() || view >= vk.mDynamicSpans.size())
            return;
        struct Params
        {
            VkDeviceAddress mSamples;
            VkDeviceAddress mCommands;
            VkDeviceAddress mDynamic;
            std::array<std::uint32_t, 2> mStaticSpan;
            std::array<std::uint32_t, 2> mOrderedSpan;
            std::array<std::uint32_t, 2> mDynamicSpan;
            std::array<std::uint32_t, 2> mGateSpan;
            std::array<std::uint32_t, 2> mFadeSpan;
            std::array<std::uint32_t, 2> mFadeGateSpan;
            std::array<std::uint32_t, 2> mSlabGateSpan;
        };
        static_assert(sizeof(Params) == 80);
        const auto ordered = vk.mOrderedSpans[view];
        const auto dynamic = vk.mDynamicSpans[view];
        Vk::Arena& samples = vk.mReflectionSamples[vk.mSlotIndex];
        const std::uint32_t fades = vk.splits(view) ? vk.mCommandCount : 0;
        const Params params{ samples.mAddress, vk.mCommand.mAddress, vk.mDynamicCommand.mAddress,
            { view * vk.mCommandCount, vk.mCommandCount }, { ordered.first, ordered.second },
            { dynamic.first, dynamic.second }, { vk.gate(view + 1, 0), vk.mBucketCount },
            { vk.mFadeCommand + view * vk.mCommandCount, fades },
            { vk.fadeGate(view, 0), fades != 0 ? vk.mBucketCount : 0 },
            { vk.mSlabGate, vk.mSlabsPacked && view == vk.mSlabView ? sSlabs * vk.mDepthBucketCount : 0 } };
        const auto fits = [](const Vk::Arena& arena, const std::array<std::uint32_t, 2>& span) {
            return span[1] == 0
                || (arena.mAddress != 0 && (VkDeviceSize{ span[0] } + span[1]) * sizeof(GpuCommand) <= arena.mCapacity);
        };
        if (!fits(vk.mCommand, params.mStaticSpan) || !fits(vk.mCommand, params.mOrderedSpan)
            || !fits(vk.mDynamicCommand, params.mDynamicSpan) || !fits(vk.mCommand, params.mGateSpan)
            || !fits(vk.mCommand, params.mFadeSpan) || !fits(vk.mCommand, params.mFadeGateSpan)
            || !fits(vk.mCommand, params.mSlabGateSpan))
            return;
        const std::uint32_t count = std::max({ params.mStaticSpan[1], params.mOrderedSpan[1], params.mDynamicSpan[1],
            params.mGateSpan[1], params.mFadeSpan[1], params.mFadeGateSpan[1], params.mSlabGateSpan[1] });
        if (count == 0)
            return;
        Vulkan::FrameRing& ring = *vk.mDevice.mRing;
        const VkCommandBuffer commands = ring.commands();
        ring.beginTimestamp("gpu.reflection.suppress");
        vkCmdCopyQueryPoolResults(commands, vk.mReflectionQueries, static_cast<std::uint32_t>(vk.mSlotIndex), 1,
            samples.mBuffer, 0, 8, VK_QUERY_RESULT_WAIT_BIT | VK_QUERY_RESULT_64_BIT);
        std::array<VkBufferMemoryBarrier2, 8> before{};
        std::uint32_t barriers = 1;
        before[0].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
        before[0].srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        before[0].srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        before[0].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        before[0].dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
        before[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        before[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        before[0].buffer = samples.mBuffer;
        before[0].size = 8;
        const auto commandBarrier = [&](const Vk::Arena& arena, const std::array<std::uint32_t, 2>& span) {
            if (span[1] == 0)
                return;
            VkBufferMemoryBarrier2& barrier = before[barriers++];
            barrier = before[0];
            barrier.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT
                | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
            barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT
                | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;
            barrier.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
            barrier.buffer = arena.mBuffer;
            barrier.offset = VkDeviceSize{ span[0] } * sizeof(GpuCommand);
            barrier.size = VkDeviceSize{ span[1] } * sizeof(GpuCommand);
        };
        commandBarrier(vk.mCommand, params.mStaticSpan);
        commandBarrier(vk.mCommand, params.mOrderedSpan);
        commandBarrier(vk.mDynamicCommand, params.mDynamicSpan);
        commandBarrier(vk.mCommand, params.mGateSpan);
        commandBarrier(vk.mCommand, params.mFadeSpan);
        commandBarrier(vk.mCommand, params.mFadeGateSpan);
        commandBarrier(vk.mCommand, params.mSlabGateSpan);
        vk.mDevice.mDevice->commands().barrier(
            commands, {}, {}, std::span<const VkBufferMemoryBarrier2>(before.data(), barriers));
        vk.dispatch(Vk::StageReflection, &params, sizeof(params), (count + 63) / 64, 1);
        for (std::uint32_t index = 1; index < barriers; ++index)
        {
            VkBufferMemoryBarrier2& barrier = before[index];
            barrier.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            barrier.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
            barrier.dstStageMask = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
            barrier.dstAccessMask = VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;
        }
        vk.mDevice.mDevice->commands().barrier(
            commands, {}, {}, std::span<const VkBufferMemoryBarrier2>(before.data() + 1, barriers - 1));
        ring.endTimestamp();
    }

    bool GpuScene::readsPassInput(const Clockwork::DrawPass& pass, std::uint32_t binding)
    {
        if (mVk == nullptr || !isEnabled())
            return false;
        thread_local std::vector<PreparedRange> ranges;
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            const osg::Camera* const camera = pass.mCamera != nullptr ? pass.mCamera : mPrepassCamera;
            const auto record = mViews.find(ViewKey(mDispatchFrame, camera));
            if (record == mViews.end() || !record->second.mDispatched)
                return false;
            collectRanges(record->second.mViewIndex, pass, ranges);
        }
        for (const PreparedRange& range : ranges)
        {
            const std::shared_ptr<const Shader::SpirvProgram> program = mVk->twin(*this, *range.mProgram);
            if (program != nullptr && mVk->reads(*program, binding))
                return true;
        }
        return false;
    }

    bool GpuScene::twinsCurrent() const
    {
        return mVk != nullptr && mVk->mRebuild == nullptr;
    }

    bool GpuScene::twinsPending() const
    {
        // A scene that records no frames never switches.
        return mVk != nullptr && isEnabled()
            && (mVk->mRebuild != nullptr || mVk->mTwinGeneration != mShaderManager.getDefineGeneration());
    }

    void GpuScene::setFlipDefines(std::map<std::string, std::string> defines)
    {
        if (mVk != nullptr)
            mVk->mFlipDefines = std::move(defines);
    }

    bool GpuScene::flipPending() const
    {
        if (mVk == nullptr || !isEnabled() || mVk->mGraphics == nullptr || mVk->mFlipDefines.empty()
            || mVk->mTwins.empty())
            return false;
        const std::tuple covered{ mShaderManager.getDefineGeneration(), mVk->mTwins.size(), mVk->mGraphics->size() };
        return mVk->mFlip != nullptr || mVk->mFlipCovered != covered;
    }

    std::size_t GpuScene::takeMisses()
    {
        return mVk != nullptr ? std::exchange(mVk->mMissed, 0) : 0;
    }

    void GpuScene::Vk::rebuildTwins(GpuScene& scene, std::uint64_t generation)
    {
        if (mRebuild == nullptr || mRebuild->mGeneration != generation)
        {
            // The new state may be the prepared one.
            mFlipPrograms.clear();
            // Nothing drew with twins yet, so switch at once.
            if (mTwins.empty())
            {
                mTwinGeneration = generation;
                mRebuild = nullptr;
                return;
            }
            // Twins reading no changed define stay as they are.
            std::vector<TwinKey> changed;
            for (const auto& [key, twin] : mTwins)
                if (twin == nullptr || scene.mShaderManager.twinChanged(*twin, mTwinGeneration))
                    changed.push_back(key);
            if (changed.empty())
            {
                mTwinGeneration = generation;
                mRebuild = nullptr;
                return;
            }
            Clockwork::CompileScope::require("scene shader rebuild");
            auto rebuild = std::make_shared<TwinRebuild>();
            rebuild->mGeneration = generation;
            rebuild->mLeft = changed.size();
            mRebuild = rebuild;
            // Each twin compiles as its own task on the workers.
            for (const TwinKey& key : changed)
                mGraphics->post(
                    [rebuild, key, program = osg::ref_ptr<const osg::Program>(std::get<0>(key)),
                        &shaders = scene.mShaderManager, mode = GpuScene::sMaterialMode, target = mDevice.mTarget] {
                        std::shared_ptr<const Shader::SpirvProgram> compiled;
                        std::exception_ptr error;
                        // Newer defines start their own rebuild.
                        if (shaders.getDefineGeneration() == rebuild->mGeneration)
                        {
                            try
                            {
                                compiled = shaders.getSpirvProgram(
                                    *program, mode, target, false, std::get<1>(key), twinDefines(key));
                                if (compiled == nullptr)
                                {
                                    Log(Debug::Error) << "A required scene shader did not rebuild";
                                    throw Clockwork::PreparationError{};
                                }
                            }
                            catch (...)
                            {
                                error = std::current_exception();
                            }
                        }
                        const std::lock_guard<std::mutex> lock(rebuild->mMutex);
                        if (compiled != nullptr)
                            rebuild->mTwins.emplace(key, std::move(compiled));
                        if (error != nullptr && rebuild->mError == nullptr)
                            rebuild->mError = std::move(error);
                        --rebuild->mLeft;
                    },
                    mPostTwins);
            return;
        }
        TwinRebuild& rebuild = *mRebuild;
        {
            const std::lock_guard<std::mutex> lock(rebuild.mMutex);
            if (rebuild.mLeft != 0)
            {
                Clockwork::CompileScope::require("pending scene shader rebuild");
                return;
            }
            if (rebuild.mError != nullptr)
                Clockwork::rethrowPreparation(rebuild.mError);
        }
        if (!rebuild.mRequested)
        {
            // Shared stages can split when their sources reload.
            using Stages = std::pair<std::uint64_t, std::uint64_t>;
            std::map<Stages, std::map<Stages, std::shared_ptr<const Shader::SpirvProgram>>> replaced;
            for (const auto& [key, twin] : mTwins)
            {
                const auto found = rebuild.mTwins.find(key);
                if (twin == nullptr || found == rebuild.mTwins.end() || found->second == nullptr)
                    continue;
                const auto& next = found->second;
                replaced[{ twin->mVertexHash, twin->mFragmentHash }].emplace(
                    Stages{ next->mVertexHash, next->mFragmentHash }, next);
                replaced[{ twin->mVertexHash, 0 }].emplace(Stages{ next->mVertexHash, 0 }, next);
            }
            for (const Clockwork::PipelineKey& old : mGraphics->keys())
            {
                const auto found = replaced.find({ old.mVertex, old.mFragment });
                if (found == replaced.end())
                    continue;
                for (const auto& [stages, twin] : found->second)
                {
                    Clockwork::PipelineKey key = old;
                    key.mVertex = stages.first;
                    key.mFragment = stages.second;
                    if (!(key == old))
                        rebuild.mWaiting.emplace_back(key, twin);
                }
            }
            rebuild.mRequested = true;
        }
        std::erase_if(rebuild.mWaiting,
            [&](const auto& waiting) { return mGraphics->request(waiting.first, waiting.second) != VK_NULL_HANDLE; });
        if (!rebuild.mWaiting.empty())
            return;
        // Twins compiled during the rebuild already saw these defines.
        for (auto& [key, twin] : rebuild.mTwins)
            mTwins[key] = std::move(twin);
        mBlocks.clear();
        mReads.clear();
        mProbeDepth.clear();
        mTwinGeneration = generation;
        mRebuild = nullptr;
    }

    void GpuScene::Vk::prepareFlip(GpuScene& scene, std::uint64_t generation)
    {
        if (mGraphics == nullptr || mFlipDefines.empty() || mTwins.empty())
            return;
        if (mFlip == nullptr || mFlip->mGeneration != generation)
        {
            if (mFlipCovered == std::tuple{ generation, mTwins.size(), mGraphics->size() })
                return;
            mFlipPrograms.clear();
            auto flip = std::make_shared<TwinRebuild>();
            flip->mGeneration = generation;
            flip->mLeft = mTwins.size();
            mFlip = flip;
            for (const auto& [key, twin] : mTwins)
            {
                Shader::ShaderManager::DefineMap defines = twinDefines(key);
                // State defines win, so these stand in for global ones.
                for (const auto& [name, value] : mFlipDefines)
                    defines[name] = value;
                mGraphics->post(
                    [flip, key, defines = std::move(defines),
                        program = osg::ref_ptr<const osg::Program>(std::get<0>(key)), &shaders = scene.mShaderManager,
                        mode = GpuScene::sMaterialMode, target = mDevice.mTarget] {
                        std::shared_ptr<const Shader::SpirvProgram> compiled;
                        if (shaders.getDefineGeneration() == flip->mGeneration)
                        {
                            try
                            {
                                compiled
                                    = shaders.getSpirvProgram(*program, mode, target, false, std::get<1>(key), defines);
                            }
                            catch (const std::exception& error)
                            {
                                // The slider's own rebuild reports it.
                                Log(Debug::Verbose) << "Other GI twin failed: " << error.what();
                            }
                        }
                        const std::lock_guard<std::mutex> lock(flip->mMutex);
                        if (compiled != nullptr)
                            flip->mTwins.emplace(key, std::move(compiled));
                        --flip->mLeft;
                    },
                    mPostTwins);
            }
            return;
        }
        TwinRebuild& flip = *mFlip;
        {
            const std::lock_guard<std::mutex> lock(flip.mMutex);
            if (flip.mLeft != 0)
                return;
        }
        if (!flip.mRequested)
        {
            using Stages = std::pair<std::uint64_t, std::uint64_t>;
            std::map<Stages, std::map<Stages, std::shared_ptr<const Shader::SpirvProgram>>> flipped;
            for (const auto& [key, twin] : mTwins)
            {
                const auto found = flip.mTwins.find(key);
                if (twin == nullptr || found == flip.mTwins.end())
                    continue;
                const auto& next = found->second;
                if (next->mVertexHash != twin->mVertexHash || next->mFragmentHash != twin->mFragmentHash)
                    mFlipPrograms.insert(next);
                flipped[{ twin->mVertexHash, twin->mFragmentHash }].emplace(
                    Stages{ next->mVertexHash, next->mFragmentHash }, next);
                flipped[{ twin->mVertexHash, 0 }].emplace(Stages{ next->mVertexHash, 0 }, next);
            }
            for (const Clockwork::PipelineKey& old : mGraphics->keys())
            {
                const auto found = flipped.find({ old.mVertex, old.mFragment });
                if (found == flipped.end())
                    continue;
                for (const auto& [stages, twin] : found->second)
                {
                    Clockwork::PipelineKey key = old;
                    key.mVertex = stages.first;
                    key.mFragment = stages.second;
                    if (!(key == old))
                        flip.mWaiting.emplace_back(key, twin);
                }
            }
            flip.mRequested = true;
            Log(Debug::Verbose) << "Other GI state: " << flip.mTwins.size() << " twins, " << flip.mWaiting.size()
                                << " pipelines";
        }
        std::erase_if(flip.mWaiting,
            [&](const auto& waiting) { return mGraphics->request(waiting.first, waiting.second) != VK_NULL_HANDLE; });
        if (!flip.mWaiting.empty())
            return;
        mFlip = nullptr;
        mFlipCovered = { generation, mTwins.size(), mGraphics->size() };
    }

    bool GpuScene::hasRanges(const Clockwork::DrawPass& pass)
    {
        if (mVk == nullptr || !isEnabled())
            return false;
        thread_local std::vector<PreparedRange> ranges;
        const std::lock_guard<std::mutex> lock(mMutex);
        const osg::Camera* const camera = pass.mCamera != nullptr ? pass.mCamera : mPrepassCamera;
        const auto record = mViews.find(ViewKey(mDispatchFrame, camera));
        if (record == mViews.end() || !record->second.mDispatched)
            return false;
        collectRanges(record->second.mViewIndex, pass, ranges);
        return !ranges.empty();
    }

    void GpuScene::setLayers(bool enabled, std::uint32_t width, std::uint32_t height, std::uint32_t samples)
    {
        if (mVk == nullptr)
            return;
        Vk& vk = *mVk;
        const VkDeviceSize pixels = VkDeviceSize{ width } * height;
        std::uint32_t count = enabled ? vk.layerCountAt(width, height, samples) : 0;
        // A size whose slots failed stays ordered until a resize.
        if (vk.mLayerRefused == std::array{ width, height, count })
            count = 0;
        // Another size or count shifts the depths onto slot bytes.
        const bool relaid = count != vk.mLayerCount || width != vk.mLayerWidth || height != vk.mLayerHeight;
        vk.mLayersActive = false;
        vk.mLayerCount = count;
        if (count == 0)
        {
            mLayersDrawn.store(0, std::memory_order_relaxed);
            // Off costs no memory.
            if (vk.mLayerSlots.mBuffer != VK_NULL_HANDLE)
            {
                Vulkan::retireBuffer(*vk.mDevice.mRing, vk.mDevice.mDevice->allocator(),
                    { std::exchange(vk.mLayerSlots.mBuffer, VK_NULL_HANDLE),
                        std::exchange(vk.mLayerSlots.mMemory, VK_NULL_HANDLE) },
                    vk.pending());
                vk.mLayerSlots.mCapacity = 0;
                vk.mLayerSlots.mAddress = 0;
            }
            return;
        }
        const VkBuffer before = vk.mLayerSlots.mBuffer;
        // Cap at the need; growth headroom would add half again.
        const VkDeviceSize bytes = layerBytes(count, width, height);
        if (!vk.grow(vk.mLayerSlots, bytes, bytes, false))
        {
            if (!std::exchange(vk.mLayerWarned, true))
                Log(Debug::Warning) << "Blended layers stay ordered: no memory for their slots";
            vk.mLayerRefused = { width, height, count };
            mLayersDrawn.store(0, std::memory_order_relaxed);
            return;
        }
        const VkCommandBuffer commands = vk.mDevice.mRing->commands();
        const auto barrier
            = [&](VkPipelineStageFlags2 from, VkAccessFlags2 wrote, VkPipelineStageFlags2 to, VkAccessFlags2 access) {
                  vk.mDevice.mDevice->commands().barrier(commands, Vulkan::memoryBarrier(from, wrote, to, access));
              };
        constexpr VkPipelineStageFlags2 shaders
            = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        // Slots, depths and marks start empty; composites keep them so.
        const bool fresh = vk.mLayerSlots.mBuffer != before || relaid;
        // Each frame's composites start from empty block flags.
        const bool fill = std::exchange(vk.mLayerComposites, 0) != 0 || fresh;
        const bool kept = std::exchange(vk.mLayerKept, false) && !fresh;
        // Kept slots lie only in blocks the stores flagged.
        const bool reset = kept && vk.mRunnable[Vk::StageLayerReset];
        const VkPipelineStageFlags2 resetStage = reset ? VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT : 0;
        if (fill)
            barrier(shaders, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_CLEAR_BIT | resetStage,
                VK_ACCESS_2_TRANSFER_WRITE_BIT
                    | (reset ? VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT : 0));
        if (fresh)
        {
            const VkDeviceSize slots = VkDeviceSize{ count } * pixels * sizeof(std::uint64_t);
            vkCmdFillBuffer(commands, vk.mLayerSlots.mBuffer, 0, slots, 0xffffffffu);
            vkCmdFillBuffer(commands, vk.mLayerSlots.mBuffer, slots, bytes - slots, 0u);
            Log(Debug::Info) << "Blended layers: " << count << " a pixel in " << (vk.mLayerSlots.mCapacity >> 20)
                             << " MiB";
        }
        else if (fill)
        {
            if (reset)
            {
                const LayerParams params{ vk.mLayerSlots.mAddress, width, static_cast<std::uint32_t>(pixels), 0, count,
                    0, samples };
                vk.dispatch(Vk::StageLayerReset, &params, sizeof(params), (width + 15) / 16, (height + 15) / 16);
                // The flag fill waits for the reset's reads.
                barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_NONE, VK_PIPELINE_STAGE_2_CLEAR_BIT,
                    VK_ACCESS_2_NONE);
            }
            else if (kept)
                vkCmdFillBuffer(commands, vk.mLayerSlots.mBuffer, 0,
                    VkDeviceSize{ count } * pixels * sizeof(std::uint64_t), 0xffffffffu);
            const VkDeviceSize flags = layerBlockBytes(width, height);
            vkCmdFillBuffer(commands, vk.mLayerSlots.mBuffer, bytes - flags, flags, 0u);
        }
        barrier(VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | (fill ? VK_PIPELINE_STAGE_2_CLEAR_BIT : 0) | resetStage,
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | (fill ? VK_ACCESS_2_TRANSFER_WRITE_BIT : 0), shaders,
            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        vk.mLayerWidth = width;
        vk.mLayerHeight = height;
        vk.mLayersActive = true;
        mLayersDrawn.store(1, std::memory_order_relaxed);
        // The frame driver fills it once it drives the pass.
        if (vk.mLayerLightDriven && vk.mLayerLightRead)
            vk.createLayerLight();
        // Prepare and draws read one frame's kinds.
        vk.mLayerable = vk.mLayerKinds;
        for (std::uint16_t& kind : vk.mLayerable)
            if ((kind & 16) != 0)
                kind = 0;
    }

    bool GpuScene::layersFit(std::uint32_t width, std::uint32_t height, std::uint32_t samples) const
    {
        return mVk != nullptr && mVk->layerCountAt(width, height, samples) != 0;
    }

    std::optional<bool> GpuScene::layersDrawn() const
    {
        const int drawn = mLayersDrawn.load(std::memory_order_relaxed);
        if (drawn < 0)
            return std::nullopt;
        return drawn != 0;
    }

    bool GpuScene::layersExpected(std::uint32_t width, std::uint32_t height, std::uint32_t samples) const
    {
        const std::optional<bool> drawn = layersDrawn();
        return drawn.has_value() ? *drawn : layersFit(width, height, samples);
    }

    bool GpuScene::Vk::layersPossible() const
    {
        return mLayersActive || layerCountAt(1, 1, mDevice.mDevice->caps().mSamples) != 0;
    }

    std::uint32_t GpuScene::Vk::layerCountAt(std::uint32_t width, std::uint32_t height, std::uint32_t samples) const
    {
        const Vulkan::VulkanCaps& caps = mDevice.mDevice->caps();
        const VkDeviceSize pixels = VkDeviceSize{ width } * height;
        const bool coverage = samples == VK_SAMPLE_COUNT_1_BIT || caps.mPostDepthCoverage || caps.mSampleRateShading;
        return caps.mLayerAtomics && caps.mPixelInterlock && coverage && pixels != 0
            ? layerCount(caps.mBudget, width, height, mStorageLimit)
            : 0;
    }

    bool GpuScene::layered(const Clockwork::DrawPass& pass)
    {
        if (mVk == nullptr || !mVk->mLayersActive || !isEnabled())
            return false;
        thread_local std::vector<PreparedRange> ranges;
        const std::lock_guard<std::mutex> lock(mMutex);
        const osg::Camera* const camera = pass.mCamera != nullptr ? pass.mCamera : mPrepassCamera;
        const auto record = mViews.find(ViewKey(mDispatchFrame, camera));
        if (record == mViews.end() || !record->second.mDispatched)
            return false;
        collectRanges(record->second.mViewIndex, pass, ranges);
        return std::any_of(
            ranges.begin(), ranges.end(), [](const PreparedRange& range) { return range.mLayer != LayerRound::None; });
    }

    void GpuScene::Vk::prepareLayers(GpuScene& scene)
    {
        const std::uint64_t generation = scene.mShaderManager.getDefineGeneration();
        if (mComposeGeneration != generation)
        {
            Clockwork::CompileScope::require("layer composite");
            mComposeGeneration = generation;
            auto program = std::make_unique<Shader::SpirvProgram>();
            auto tint = std::make_unique<Shader::SpirvProgram>();
            const bool interlock = mLayerInterlock && mDevice.mDevice->caps().mPixelInterlock;
            const auto stage
                = [&](const char* name, Shader::SpirvStage spirv, bool tinted, std::vector<std::uint32_t>& code) {
                      const Shader::ShaderManager::DefineMap defines{ { "layerInterlock", interlock ? "1" : "0" },
                          { "layerTint", tinted ? "1" : "0" } };
                      std::optional<std::vector<std::uint32_t>> compiled
                          = scene.mShaderManager.compileTemplate(name, defines, spirv, mDevice.mTarget);
                      if (!compiled.has_value())
                          return false;
                      code = std::move(*compiled);
                      return true;
                  };
            if (stage("clockwork/layers.vert", Shader::SpirvStage::Vertex, false, program->mVertex)
                && stage("clockwork/layers.frag", Shader::SpirvStage::Fragment, false, program->mFragment)
                && stage("clockwork/layers.frag", Shader::SpirvStage::Fragment, true, tint->mFragment))
            {
                tint->mVertex = program->mVertex;
                if (mComposeProgram == nullptr || mComposeProgram->mVertex != program->mVertex
                    || mComposeProgram->mFragment != program->mFragment || mTintProgram->mFragment != tint->mFragment)
                {
                    const VkDevice device = mDevice.mDevice->handle();
                    for (const auto& [shape, pipeline] : mComposers)
                        if (pipeline != VK_NULL_HANDLE)
                            mDevice.mRing->retire(
                                [device, pipeline] { vkDestroyPipeline(device, pipeline, nullptr); }, pending());
                    mComposers.clear();
                    mComposeProgram = std::move(program);
                    mTintProgram = std::move(tint);
                }
            }
            else
            {
                mComposeProgram.reset();
                Log(Debug::Error) << "Blended layers have no composite shader";
            }
        }
        if (mComposeProgram == nullptr)
            throw Clockwork::PreparationError{};
        if (mProfile.mColourFormat == VK_FORMAT_UNDEFINED)
            return;
        Clockwork::DrawPass pass;
        pass.mColourFormat = mProfile.mColourFormat;
        pass.mNormalsFormat = mProfile.mNormalsFormat;
        pass.mDepthFormat = mProfile.mDepthFormat;
        for (const auto samples : { mProfile.mSamples, mProfile.mFirstPersonSamples })
        {
            pass.mSamples = samples;
            if (composer(pass, true, false) == VK_NULL_HANDLE || composer(pass, false, false) == VK_NULL_HANDLE
                || composer(pass, false, true) == VK_NULL_HANDLE)
                throw Clockwork::PreparationError{};
        }
    }

    void GpuScene::composeLayers(const Clockwork::DrawPass& pass)
    {
        Vk& vk = *mVk;
        // Gameplay keeps the installed composite; preparation rebuilds it.
        if (vk.mComposeGeneration != mShaderManager.getDefineGeneration() && Clockwork::CompileScope::allowed())
            vk.prepareLayers(*this);
        if (vk.mComposeProgram == nullptr)
            return;
        const bool depth = std::exchange(vk.mLayerDepth, false);
        const bool tint = std::exchange(vk.mLayerTint, false);
        const bool keep = std::exchange(vk.mLayerKeep, false);
        vk.mLayerKept = vk.mLayerKept || keep;
        const std::uint32_t bounds = std::min(vk.mLayerComposites, sLayerBlockSets - 1);
        // Front blends test the depth from before the stored surfaces.
        vk.mLayerDepthLate = keep && depth;
        vk.mLayerDepthBounds = bounds;
        for (const bool depthOnly : { true, false })
        {
            if (depthOnly && (!depth || keep))
                continue;
            if (!vk.composeDraw(pass, depthOnly, tint && !depthOnly, keep, bounds))
                return;
        }
        // Later stores flag the next set.
        ++vk.mLayerComposites;
    }

    bool GpuScene::Vk::composeDraw(
        const Clockwork::DrawPass& pass, bool depth, bool tint, bool keep, std::uint32_t bounds)
    {
        const VkPipeline pipeline = composer(pass, depth, tint);
        if (pipeline == VK_NULL_HANDLE)
            return false;
        const VkCommandBuffer commands = mDevice.mRing->commands();
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        const LayerParams params{ mLayerSlots.mAddress, mLayerWidth, mLayerWidth * mLayerHeight,
            (depth ? 1 : 0) | (keep ? 2 : 0), mLayerCount, bounds, static_cast<std::uint32_t>(pass.mSamples) };
        vkCmdPushConstants(commands, mDevice.mLayouts->pipeline(), sPushStages, 0, sizeof(params), &params);
        // Two triangles per block; unflagged blocks collapse.
        vkCmdDraw(commands, 6 * layerBlocks(mLayerWidth, mLayerHeight), depth ? 1 : params.mSamples, 0, 0);
        return true;
    }

    VkPipeline GpuScene::Vk::composer(const Clockwork::DrawPass& pass, bool depth, bool tint)
    {
        const auto shape
            = std::tuple(pass.mColourFormat, pass.mNormalsFormat, pass.mDepthFormat, pass.mSamples, depth, tint);
        VkPipeline& pipeline = mComposers[shape];
        if (pipeline == VK_NULL_HANDLE)
        {
            Clockwork::CompileScope::require("layer pipeline");
            Clockwork::PipelineKey key;
            key.mColourFormat = pass.mColourFormat;
            key.mNormalsFormat = pass.mNormalsFormat;
            key.mNormalsWrite = false;
            key.mDepthFormat = pass.mDepthFormat;
            // Opaque samples keep their nearer depth.
            key.mDepthTest = depth;
            key.mDepthWrite = depth;
            key.mDepthCompare = VK_COMPARE_OP_GREATER_OR_EQUAL;
            key.mSamples = pass.mSamples;
            key.mCullMode = VK_CULL_MODE_NONE;
            // The layers over the scene: colour plus its transmittance.
            key.mBlend = !depth;
            key.mSourceFactor = VK_BLEND_FACTOR_ONE;
            key.mDestinationFactor = VK_BLEND_FACTOR_SRC_ALPHA;
            key.mColourMask
                = depth ? 0 : VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
            key.mPostPass = true;
            // Scene draws set the front face before composites rebind.
            key.mDynamicFrontFace = mDevice.mDevice->caps().mDynamicFrontFace;
            pipeline = Clockwork::buildPipeline(
                *mDevice.mDevice, *mDevice.mLayouts, *mDevice.mCache, key, tint ? *mTintProgram : *mComposeProgram);
            if (pipeline != VK_NULL_HANDLE)
                mDevice.mDevice->setName(Vulkan::objectHandle(pipeline), VK_OBJECT_TYPE_PIPELINE, "layer composite");
        }
        return pipeline;
    }

    void GpuScene::Vk::prepareHeat(GpuScene& scene)
    {
        const std::uint64_t generation = scene.mShaderManager.getDefineGeneration();
        if (mHeatGeneration == generation)
            return;
        Clockwork::CompileScope::require("heat pipeline");
        mHeatGeneration = generation;
        for (std::size_t arms = 0; arms < mHeatPipelines.size(); ++arms)
        {
            auto program = std::make_unique<Shader::SpirvProgram>();
            Shader::ShaderManager& shaders = scene.mShaderManager;
            std::optional<std::vector<std::uint32_t>> vertex
                = shaders.compileTemplate("clockwork/heat.vert", {}, Shader::SpirvStage::Vertex, mDevice.mTarget);
            std::optional<std::vector<std::uint32_t>> fragment = vertex.has_value()
                ? shaders.compileTemplate("clockwork/heat.frag", { { "armsDepth", std::to_string(arms) } },
                    Shader::SpirvStage::Fragment, mDevice.mTarget)
                : std::nullopt;
            if (!fragment.has_value())
            {
                Log(Debug::Error) << "Heat haze has no shader";
                return;
            }
            program->mVertex = std::move(*vertex);
            program->mFragment = std::move(*fragment);
            const std::unique_ptr<const Shader::SpirvProgram>& current = mHeatPrograms[arms];
            if (current != nullptr && current->mVertex == program->mVertex && current->mFragment == program->mFragment)
                continue;
            Clockwork::PipelineKey key;
            key.mColourFormat = sHeatFormat;
            key.mDepthTest = false;
            key.mDepthWrite = false;
            key.mCullMode = VK_CULL_MODE_NONE;
            // Offsets and occlusion add up; alpha stays cleared.
            key.mBlend = true;
            key.mSourceFactor = VK_BLEND_FACTOR_ONE;
            key.mDestinationFactor = VK_BLEND_FACTOR_ONE;
            key.mColourMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
            key.mPostPass = true;
            const VkPipeline built
                = Clockwork::buildPipeline(*mDevice.mDevice, *mDevice.mLayouts, *mDevice.mCache, key, *program);
            if (built == VK_NULL_HANDLE)
                return;
            mDevice.mDevice->setName(Vulkan::objectHandle(built), VK_OBJECT_TYPE_PIPELINE, "heat haze");
            if (mHeatPipelines[arms] != VK_NULL_HANDLE)
            {
                const VkDevice device = mDevice.mDevice->handle();
                const VkPipeline old = mHeatPipelines[arms];
                mDevice.mRing->retire([device, old] { vkDestroyPipeline(device, old, nullptr); }, pending());
            }
            mHeatPipelines[arms] = built;
            mHeatPrograms[arms] = std::move(program);
        }
    }

    void GpuScene::gatherHeatLocked(const ViewRecord& view)
    {
        Vk& vk = *mVk;
        vk.mHeatFrame = mDispatchFrame;
        vk.mHeat.clear();
        if (vk.mHeatPipelines[0] == VK_NULL_HANDLE || (mHotChunks == 0 && view.mHeat.empty()))
            return;
        const osg::Vec3d eye = osg::Matrixd::inverse(view.mRelativeView).getTrans() + view.mOrigin;
        thread_local std::vector<std::pair<double, osg::BoundingBoxd>> near;
        near.clear();
        const auto consider = [&](const osg::BoundingBoxd& box) {
            const osg::Vec3d closest(std::clamp(eye.x(), box.xMin(), box.xMax()),
                std::clamp(eye.y(), box.yMin(), box.yMax()), std::clamp(eye.z(), box.zMin(), box.zMax()));
            const double distance = (closest - eye).length();
            if (distance < sHeatReach && !isCulled(view, osg::BoundingSphered(box.center(), box.radius())))
                near.emplace_back(distance, box);
        };
        if (mHotChunks != 0)
            for (const ViewRecord::ChunkRef& reference : view.mChunks)
                if (reference.mSlot < mChunkHeat.size()
                    && mChunks[reference.mSlot].mGeneration == reference.mGeneration)
                    for (const osg::BoundingBoxd& box : mChunkHeat[reference.mSlot])
                        consider(box);
        // Cull keeps the captured objects' boxes.
        for (const osg::BoundingBoxd& box : view.mHeat)
            consider(box);
        // Chunks a view adds twice draw once.
        std::sort(near.begin(), near.end(), [](const auto& left, const auto& right) {
            return std::tuple(left.first, left.second.xMin(), left.second.yMin(), left.second.zMin())
                < std::tuple(right.first, right.second.xMin(), right.second.yMin(), right.second.zMin());
        });
        near.erase(std::unique(near.begin(), near.end()), near.end());
        for (std::size_t index = 0; index < std::min(near.size(), sHeatBoxes); ++index)
            vk.mHeat.push_back(near[index].second);
        vk.mHeatOrigin = view.mOrigin;
        vk.mHeatView = view.mRelativeView;
        vk.mHeatProjection = view.mProjection;
    }

    void GpuScene::gatherGlowLocked(const ViewRecord& view)
    {
        Vk& vk = *mVk;
        vk.mGlowFrame = mDispatchFrame;
        vk.mGlow.clear();
        vk.mEmitters.clear();
        vk.mEmitterStorage.clear();
        vk.mEmitterGroups = 0;
        // Without the bounce nothing reads the patches.
        if (vk.mBounce.mImage == VK_NULL_HANDLE || Settings::vulkanShading().mIndirectLight <= 0.f)
            return;
        const osg::Vec3d eye = osg::Matrixd::inverse(view.mRelativeView).getTrans() + view.mOrigin;
        gatherEmittersLocked(eye);
        if (mGlowChunks == 0)
            return;
        const unsigned int mode = mNightDayMode.load(std::memory_order_relaxed);
        const unsigned int last = mLastNightDayMode.load(std::memory_order_relaxed);
        // A switch fades its children as the cull does.
        const float left = last == mode
            ? 0.f
            : std::clamp(
                1.f - (fadeClock() - mNightDaySwitched.load(std::memory_order_relaxed)) / sFadeInSeconds, 0.f, 1.f);
        thread_local std::vector<std::pair<double, std::size_t>> near;
        near.clear();
        const auto chebyshev = [&](const osg::Vec3d& at) {
            const osg::Vec3d away = at - eye;
            return std::max({ std::abs(away.x()), std::abs(away.y()), std::abs(away.z()) });
        };
        // Residents hold the active cells, seen or not.
        for (const Resident& resident : mResidents)
        {
            if (resident.mSlot >= mChunkGlow.size() || mChunkGlow[resident.mSlot].empty()
                || mChunks[resident.mSlot].mGeneration != resident.mGeneration)
                continue;
            const Chunk& chunk = mChunks[resident.mSlot];
            if (chebyshev(chunk.mBounds.center()) > sGlowReach + chunk.mBounds.radius())
                continue;
            for (const WorldGlow& patch : mChunkGlow[resident.mSlot])
            {
                float weight = 1.f;
                if (patch.mModes != 0)
                {
                    const bool current = (patch.mModes & (1u << mode)) != 0;
                    const bool before = left > 0.f && (patch.mModes & (1u << last)) != 0;
                    weight = current ? (before ? 1.f : 1.f - left) : (before ? left : 0.f);
                }
                const double distance = chebyshev(patch.mCentre);
                const double extent = std::max(patch.mAcross.length(), patch.mAlong.length());
                if (!(weight > 0.f) || distance > sGlowReach + extent)
                    continue;
                Vk::GlowRecord record{};
                for (int axis = 0; axis < 3; ++axis)
                {
                    record.mCentre[axis] = static_cast<float>(patch.mCentre[axis]);
                    record.mAcross[axis] = patch.mAcross[axis];
                    record.mAlong[axis] = patch.mAlong[axis];
                    record.mNormal[axis] = patch.mNormal[axis];
                }
                record.mAcross[3] = patch.mFlux.x() * weight;
                record.mAlong[3] = patch.mFlux.y() * weight;
                record.mNormal[3] = patch.mFlux.z() * weight;
                near.emplace_back(distance, vk.mGlow.size());
                vk.mGlow.push_back(record);
            }
        }
        if (vk.mGlow.size() <= sGlowRecords)
            return;
        // Past the cap the nearest patches stay.
        std::nth_element(near.begin(), near.begin() + sGlowRecords, near.end());
        std::vector<Vk::GlowRecord> kept;
        kept.reserve(sGlowRecords);
        for (std::size_t index = 0; index < sGlowRecords; ++index)
            kept.push_back(vk.mGlow[near[index].second]);
        vk.mGlow = std::move(kept);
    }

    void GpuScene::gatherEmittersLocked(const osg::Vec3d& eye)
    {
        Vk& vk = *mVk;
        for (auto& [system, entry] : mParticleSystems)
        {
            // Particles drawn this frame; dead or hidden ones leave.
            if (entry.mStorage == nullptr || entry.mStorage->mSimulation == nullptr
                || entry.mDrawFrame != mDispatchFrame)
                continue;
            const osg::Vec4f glow = particleGlowLocked(entry);
            if (glow == osg::Vec4f())
                continue;
            const osg::BoundingBox& box = system->getBoundingBox();
            if (box.valid())
            {
                const osg::Vec3d away = osg::Vec3d(box.center()) * entry.mWorld - eye;
                const double reach = sGlowReach + box.radius() * entry.mWorld.getScale().length();
                if (std::max({ std::abs(away.x()), std::abs(away.y()), std::abs(away.z()) }) > reach)
                    continue;
            }
            // A billboard's world size scales only with local frames.
            float scale = static_cast<float>(
                osg::Matrixd::transform3x3(osg::Vec3d(system->getAlignVectorX()), entry.mWorld).length());
            if (system->getParticleAlignment() == osgParticle::ParticleSystem::BILLBOARD
                && system->getParticleScaleReferenceFrame() != osgParticle::ParticleSystem::LOCAL_COORDINATES)
                scale = 1.f;
            Vk::EmitterTask& task = vk.mEmitters.emplace_back();
            task.mStates = entry.mStorage->mAddress;
            task.mCapacity = static_cast<std::uint32_t>(entry.mStorage->mSimulation->getCapacity());
            task.mFirstGroup = vk.mEmitterGroups;
            for (int row = 0; row < 3; ++row)
                for (int column = 0; column < 4; ++column)
                    task.mWorld[row][column] = static_cast<float>(entry.mWorld(column, row));
            task.mGlow[0] = glow.x();
            task.mGlow[1] = glow.y();
            task.mGlow[2] = glow.z();
            // The map's cover scales the light as area does.
            task.mGlow[3] = scale * std::sqrt(glow.w());
            vk.mEmitterGroups += (task.mCapacity + 255) / 256;
            vk.mEmitterStorage.push_back(entry.mStorage);
        }
    }

    bool GpuScene::hasHeat() const
    {
        return mVk != nullptr && isEnabled() && mHeatHaze.load(std::memory_order_relaxed)
            && mVk->mHeatFrame == mDispatchFrame && !mVk->mHeat.empty();
    }

    void GpuScene::drawHeat(const Clockwork::DrawPass& pass)
    {
        // The heat belongs to the main view alone.
        if (!hasHeat() || (pass.mCamera != nullptr && pass.mCamera != mPrepassCamera)
            || pass.mOpaqueDepth == VK_NULL_HANDLE || pass.mColourFormat != sHeatFormat
            || pass.mSamples != VK_SAMPLE_COUNT_1_BIT)
            return;
        Vk& vk = *mVk;
        const std::size_t arms
            = pass.mArmsDepth == VK_NULL_HANDLE ? 0 : (pass.mArmsSamples == VK_SAMPLE_COUNT_1_BIT ? 1 : 2);
        if (vk.mHeatPipelines[arms] == VK_NULL_HANDLE)
            return;
        const VkCommandBuffer commands = vk.mDevice.mRing->commands();
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, vk.mHeatPipelines[arms]);
        // The arms' depth takes the ortho depth's slot.
        const std::array<VkDescriptorImageInfo, 2> depths{ {
            { vk.mPyramidSampler, pass.mOpaqueDepth, pass.mOpaqueDepthLayout },
            { vk.mPyramidSampler, pass.mArmsDepth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
        } };
        std::array writes{ Vulkan::imageWrite(VK_NULL_HANDLE, Vulkan::Bindings::sPassOpaqueDepth, &depths[0]),
            Vulkan::imageWrite(VK_NULL_HANDLE, Vulkan::Bindings::sPassOrthoDepth, &depths[1]) };
        vk.bindPassWrites(std::span(writes).first(arms == 0 ? 1 : 2), VK_PIPELINE_BIND_POINT_GRAPHICS);

        // The noise anchors to whole periods of the world.
        const osg::Vec3d anchor(std::floor(vk.mHeatOrigin.x() / sHeatPeriod) * sHeatPeriod,
            std::floor(vk.mHeatOrigin.y() / sHeatPeriod) * sHeatPeriod,
            std::floor(vk.mHeatOrigin.z() / sHeatPeriod) * sHeatPeriod);
        const osg::Vec3d shift = vk.mHeatOrigin - anchor;
        const osg::Matrixd toClip = vk.mHeatView * vk.mHeatProjection;
        const osg::Matrixd clipToWorld
            = osg::Matrixd::inverse(toClip * Clockwork::depthCorrection(true)) * osg::Matrixd::translate(shift);
        const osg::Vec3d eye = osg::Matrixd::inverse(vk.mHeatView).getTrans() + shift;
        HeatParams params{};
        for (int index = 0; index < 16; ++index)
            params.mClipToWorld[index] = static_cast<float>(clipToWorld.ptr()[index]);
        params.mEye[0] = static_cast<float>(eye.x());
        params.mEye[1] = static_cast<float>(eye.y());
        params.mEye[2] = static_cast<float>(eye.z());
        params.mEye[3] = static_cast<float>(std::fmod(std::max(pass.mSimulationTime, 0.), sHeatCycle));
        for (const osg::BoundingBoxd& box : vk.mHeat)
        {
            // The box's screen rectangle; a corner behind fills it.
            osg::Vec2d low(1., 1.);
            osg::Vec2d high(-1., -1.);
            bool behind = false;
            for (unsigned int corner = 0; corner < 8; ++corner)
            {
                const osg::Vec4d clip = osg::Vec4d(box.corner(corner) - vk.mHeatOrigin, 1.) * toClip;
                if (clip.w() <= 1.)
                {
                    behind = true;
                    break;
                }
                const osg::Vec2d device(clip.x() / clip.w(), clip.y() / clip.w());
                low = osg::Vec2d(std::min(low.x(), device.x()), std::min(low.y(), device.y()));
                high = osg::Vec2d(std::max(high.x(), device.x()), std::max(high.y(), device.y()));
            }
            if (behind)
            {
                low = osg::Vec2d(-1., -1.);
                high = osg::Vec2d(1., 1.);
            }
            low = osg::Vec2d(std::max(low.x(), -1.), std::max(low.y(), -1.));
            high = osg::Vec2d(std::min(high.x(), 1.), std::min(high.y(), 1.));
            if (low.x() >= high.x() || low.y() >= high.y())
                continue;
            params.mRect[0] = static_cast<float>(low.x());
            params.mRect[1] = static_cast<float>(low.y());
            params.mRect[2] = static_cast<float>(high.x());
            params.mRect[3] = static_cast<float>(high.y());
            const osg::Vec3d boxLow = box._min - anchor;
            const osg::Vec3d boxHigh = box._max - anchor;
            params.mBoxLow[0] = static_cast<float>(boxLow.x());
            params.mBoxLow[1] = static_cast<float>(boxLow.y());
            params.mBoxLow[2] = static_cast<float>(boxLow.z());
            // Thin fire columns hold less air; match the lava's haze.
            const double span = std::min(box.xMax() - box.xMin(), box.yMax() - box.yMin());
            const double thin = sHeatWide / std::max(span, 1.);
            params.mBoxLow[3] = static_cast<float>(std::clamp(thin * thin, 1., sHeatBoost));
            params.mBoxHigh[0] = static_cast<float>(boxHigh.x());
            params.mBoxHigh[1] = static_cast<float>(boxHigh.y());
            params.mBoxHigh[2] = static_cast<float>(boxHigh.z());
            vkCmdPushConstants(commands, vk.mDevice.mLayouts->pipeline(), sPushStages, 0, sizeof(params), &params);
            vkCmdDraw(commands, 6, 1, 0, 0);
        }
    }

    void GpuScene::setCounting(bool counting)
    {
        if (mVk != nullptr)
            mVk->mCounting = counting;
    }

    void GpuScene::reportCounts()
    {
        const Vk& vk = *mVk;
        const Vk::Tally& tally = vk.mCountTally;
        const std::size_t stride = vk.mCountBatches;
        if (!tally.mCounted || stride == 0)
            return;
        std::uint64_t instances = 0;
        std::uint64_t commands = 0;
        std::uint64_t ordered = 0;
        std::uint64_t vertices = 0;
        std::uint64_t indices = 0;
        std::uint64_t shadowInstances = 0;
        std::uint64_t shadowCommands = 0;
        std::array<std::uint64_t, 4> main{};
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            const std::size_t views = std::min(tally.mViews.size(), vk.mCounts.size() / stride);
            for (std::size_t view = 0; view < views; ++view)
            {
                const Vk::ViewTally& dynamic = tally.mViews[view];
                std::uint64_t visible = 0;
                std::uint64_t draws = 0;
                for (std::size_t batch = 0; batch < std::min(stride, mBatches.size()); ++batch)
                {
                    const std::uint64_t count = vk.mCounts[view * stride + batch];
                    if (count == 0)
                        continue;
                    const Batch& record = mBatches[batch];
                    // An ordered bucket draws each instance alone.
                    const bool sorted
                        = record.mBucket < mBuckets.size() && mBuckets[record.mBucket].mOrder != BinOrder::State;
                    visible += count;
                    draws += sorted ? count : 1;
                    ordered += sorted ? count : 0;
                    if (record.mMesh >= mMeshes.size())
                        continue;
                    vertices += count * mMeshes[record.mMesh].mVertexCount;
                    indices += count * mMeshes[record.mMesh].mIndexCount;
                }
                instances += visible + dynamic.mDynamic;
                commands += draws + dynamic.mDynamicCommands;
                ordered += dynamic.mOrdered;
                vertices += dynamic.mVertices;
                indices += dynamic.mIndices;
                if (view == tally.mMainView)
                    main = { visible, draws, dynamic.mDynamic, dynamic.mDynamicCommands };
                if (tally.mShadowViews >> view & 1u)
                {
                    shadowInstances += visible + dynamic.mDynamic;
                    shadowCommands += draws + dynamic.mDynamicCommands;
                }
            }
        }
        mStats->setAttribute(tally.mFrame, "drawn_instances", static_cast<double>(instances));
        mStats->setAttribute(tally.mFrame, "drawn_commands", static_cast<double>(commands));
        mStats->setAttribute(tally.mFrame, "drawn_ordered", static_cast<double>(ordered));
        mStats->setAttribute(tally.mFrame, "drawn_vertices", static_cast<double>(vertices));
        mStats->setAttribute(tally.mFrame, "drawn_triangles", static_cast<double>(indices / 3));
        mStats->setAttribute(tally.mFrame, "view_lights", static_cast<double>(tally.mLights));
        mStats->setAttribute(tally.mFrame, "main_static", static_cast<double>(main[0]));
        mStats->setAttribute(tally.mFrame, "main_static_commands", static_cast<double>(main[1]));
        mStats->setAttribute(tally.mFrame, "main_dynamic", static_cast<double>(main[2]));
        mStats->setAttribute(tally.mFrame, "main_dynamic_commands", static_cast<double>(main[3]));
        mStats->setAttribute(tally.mFrame, "shadow_instances", static_cast<double>(shadowInstances));
        mStats->setAttribute(tally.mFrame, "shadow_commands", static_cast<double>(shadowCommands));
    }

    void GpuScene::recordFrame(unsigned int frame, std::size_t slot, bool allowOcclusion, bool keepPrepass)
    {
        if (mVk == nullptr || !isEnabled())
            return;
        CLOCKWORK_SCOPE("clockwork.scene");
        Vk& vk = *mVk;
        // Only preparation frames rebuild scene shader twins.
        if (const std::uint64_t defines = mShaderManager.getDefineGeneration(); Clockwork::CompileScope::allowed())
        {
            if (defines != vk.mTwinGeneration)
                vk.rebuildTwins(*this, defines);
            else
                vk.prepareFlip(*this, defines);
        }
        mSlotDraws = {};
        vk.mSlotIndex = slot;
        vk.mTerrainPairReady = false;
        readParticleBounds(slot);
        vk.mPlacementIndex = (vk.mPlacementIndex + 1) % vk.mPlacements.size();
        // Each frame allocates set 0 again.
        vk.mSetStale = true;
        vk.mComputeSet = VK_NULL_HANDLE;
        vk.mFrameSets.fill(VK_NULL_HANDLE);
        // Last frame's seed must not survive.
        vk.mSeed = {};
        vk.mReflectionReady = false;
        vk.mReflectionRanges.clear();
        vk.mDynamicSpans.clear();
        vk.mOrderedSpans.clear();
        vk.mFogReady = false;
        vk.prepareImages();
        vk.prepareFogLight();
        vk.prepareBounce();
        vk.prepareWorldSoft();
        vk.prepareSlotShares();
        vk.uploadHorizon();
        vk.uploadCloudCover();
        vk.simulateRipples();
        vk.mUploadBytes = 0;
        vk.mDispatched = 0;
        vk.readCounts(vk.mCounts);
        reportCounts();
        readTrace();
        vk.readSun(*this);
        vk.readFogTally(*this);
        vk.readSlotOverflow(*this);
        vk.readPointTally(*this);
        vk.pollRetired(*this);
        finishRays();

        {
            std::lock_guard<std::mutex> lock(mMutex);
            const Vulkan::VulkanCaps& caps = mVk->mDevice.mDevice->caps();
            mTextures->resolve(caps.mBudget, !caps.mDiscrete);
        }

        std::vector<GpuView> views;
        std::vector<std::uint32_t> lightMasks;
        ClusterState cluster;
        ClusterState reflection;
        std::optional<std::uint32_t> reflectionView;
        std::vector<ClusterState> viewClusters;
        vk.mLightSlices.clear();
        vk.mLightView = 0;
        vk.mViewSlices.clear();
        std::vector<GpuPlacement> placements;
        std::vector<SkinUpdate> skins;
        std::vector<std::vector<DynamicInstance>> dynamics;
        std::vector<std::shared_ptr<CaptureBatch>> captures;
        std::vector<std::vector<OrderedItem>>& ordered = vk.mOrderedItems;
        for (std::vector<OrderedItem>& items : ordered)
            items.clear();
        for (std::vector<std::uint32_t>& starts : vk.mOrderedRuns)
            starts.clear();
        vk.mOrderFree.clear();
        vk.mSlabView = ~0u;
        std::vector<osg::Vec4f> depthAxes;
        std::vector<Vk::SunCaster> sunCasters;
        osg::Vec3d mainOrigin;
        std::vector<std::pair<std::size_t, std::uint32_t>> drawViews;
        std::shared_ptr<RayBatch> rays;
        std::shared_ptr<const SealedFrame> sealed;
        PendingWork work;
        std::uint32_t instanceExtent = 0;
        std::uint32_t buckets = 0;
        std::vector<Id> fresh;
        // Each view takes its own aligned slice.
        const auto appendLights = [&](std::uint32_t view, const ClusterState& state, std::size_t reserve) {
            const std::size_t step = std::max<std::size_t>(1,
                static_cast<std::size_t>(
                    std::lcm<VkDeviceSize, VkDeviceSize>(vk.mStorageAlignment, sizeof(std::uint32_t)))
                    / sizeof(std::uint32_t));
            lightMasks.resize((lightMasks.size() + step - 1) / step * step);
            Vk::LightSlice& slice = vk.mLightSlices[view];
            slice.mMaskOffset = lightMasks.size() * sizeof(std::uint32_t);
            const std::vector<std::uint32_t>& masks = state.mMasks;
            lightMasks.insert(lightMasks.end(), masks.begin(), masks.end());
            if (masks.empty())
                lightMasks.push_back(0);
            slice.mMaskBytes = (lightMasks.size() + reserve) * sizeof(std::uint32_t) - slice.mMaskOffset;
        };
        bool lightView = false;
        std::size_t maskReserve = 0;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            vk.mRecycled.insert(vk.mRecycled.end(), mRecycledBuckets.begin(), mRecycledBuckets.end());
            mRecycledBuckets.clear();
            // Reused buckets cannot inherit the previous material's routing.
            for (const Id bucket : vk.mRecycled)
                if (bucket < vk.mLayerable.size())
                    vk.mLayerable[bucket] = 0;
            while (!mViews.empty() && mViews.begin()->first.first < frame)
                mViews.erase(mViews.begin());
            mDispatchFrame = frame;
            if (mUpdateFrame != frame)
            {
                mUpdateFrame = frame;
                mUpdatedMeshes.clear();
            }
            const std::size_t chunkCount = mChunks.size();
            // View slices start on storage binding boundaries.
            const std::size_t step = std::max<std::size_t>(1,
                std::lcm<VkDeviceSize, VkDeviceSize>(vk.mStorageAlignment, sizeof(GpuPlacement))
                    / sizeof(GpuPlacement));
            const std::size_t stride = (chunkCount + step - 1) / step * step;
            vk.mPlacementStride = static_cast<std::uint32_t>(stride);
            vk.mTally.mShadowViews = 0;
            vk.mTally.mMainView = ~0u;
            vk.mSplitViews = 0;
            // The main view dispatches first.
            thread_local std::vector<std::pair<const ViewKey, ViewRecord>*> order;
            order.clear();
            const auto main = mViews.find(ViewKey(frame, mPrepassCamera));
            if (main != mViews.end())
                order.push_back(&*main);
            if (main != mViews.end() && !main->second.mDispatched && main->second.mHasParams)
            {
                // Sun casters and reflections share the main fades.
                thread_local std::vector<ViewRecord*> inheriting;
                inheriting.clear();
                for (auto& [key, record] : mViews)
                    if (key.first == frame && &record != &main->second && !record.mDispatched && record.mHasParams
                        && ((record.mShadow && !record.mWorldFace)
                            || (key.second != nullptr
                                && Clockwork::drawView(*key.second) == Clockwork::sReflectionView)))
                        inheriting.push_back(&record);
                fadeChunksLocked(main->second, inheriting, frame);
            }
            for (auto& entry : mViews)
                if (main == mViews.end() || &entry != &*main)
                    order.push_back(&entry);
            for (std::pair<const ViewKey, ViewRecord>* const entry : order)
            {
                auto& [key, record] = *entry;
                if (key.first != frame || record.mDispatched || !record.mHasParams)
                    continue;
                if (views.size() >= sMaxGroupViews)
                {
                    if (!std::exchange(vk.mDroppedViews, true))
                        Log(Debug::Warning) << "The GPU scene dropped views past " << sMaxGroupViews;
                    continue;
                }
                record.mDispatched = true;
                record.mPrepared = true;
                record.mViewIndex = static_cast<std::uint32_t>(views.size());
                if (record.mShadow)
                    vk.mTally.mShadowViews |= std::uint64_t{ 1 } << record.mViewIndex;
                if (key.second == mPrepassCamera)
                    vk.mTally.mMainView = record.mViewIndex;
                assert(record.mFrame != nullptr);
                assert(sealed == nullptr || sealed == record.mFrame);
                sealed = record.mFrame;
                const std::size_t offset = placements.size();
                placements.resize(offset + stride);
                // The view's third column measures depth.
                const osg::Matrixd& view = record.mRelativeView;
                depthAxes.emplace_back(static_cast<float>(view(0, 2)), static_cast<float>(view(1, 2)),
                    static_cast<float>(view(2, 2)), static_cast<float>(view(3, 2)));
                if (ordered.size() <= record.mViewIndex)
                    ordered.resize(record.mViewIndex + 1);
                const std::size_t drawn = key.second != nullptr ? Clockwork::drawView(*key.second) : 0;
                const bool orderFree = key.second != nullptr && Clockwork::lightDepthView(drawn);
                vk.mOrderFree.push_back(orderFree);
                // A busy reflection draws its depth statics in slabs.
                const bool slabbed = key.second != nullptr && drawn == Clockwork::sReflectionView && vk.mSlabView == ~0u
                    && vk.slabsReady();
                if (prepareChunks(record, std::span<GpuPlacement>(placements).subspan(offset, chunkCount),
                        depthAxes.back(), record.mViewIndex, orderFree, ordered[record.mViewIndex], slabbed))
                    vk.mSlabView = record.mViewIndex;
                views.push_back(makeView(record));
                if (key.second == mPrepassCamera)
                {
                    vk.markWorldLayers(record, mBuckets.size());
                    vk.mTerrainFadeTime = views.back().mFade.y();
                    vk.mReceiverSpace = record.mRelativeView * record.mProjection;
                    mainOrigin = record.mOrigin;
                    vk.mWaterClip = record.mViewProj;
                    vk.mWaterOrigin = record.mOrigin;
                    if (record.mViewIndex < 64 && !keepPrepass)
                    {
                        views.back().mMeta[3] |= sViewSplitsFades;
                        vk.mSplitViews |= std::uint64_t{ 1 } << record.mViewIndex;
                    }
                }
                if (record.mCascade >= 0 && record.mCascade < static_cast<int>(Vulkan::Bindings::sShadowCascades))
                {
                    // Steady casters then draw without fragment work.
                    bool blockers = false;
                    if (key.second != nullptr)
                        key.second->getUserValue("clockworkSunBlockers", blockers);
                    // Indoor casters skip statics; blockers draw them whole.
                    if (record.mViewIndex < 64 && !blockers)
                    {
                        views.back().mMeta[3] |= sViewSplitsFades;
                        vk.mSplitViews |= std::uint64_t{ 1 } << record.mViewIndex;
                    }
                    const osg::Vec2f& texels = record.mCluster.mScreenRes;
                    sunCasters.push_back({ record.mViewIndex, static_cast<std::uint32_t>(record.mCascade),
                        record.mOrigin, record.mRelativeView * record.mProjection,
                        -osg::Vec3d(view(0, 2), view(1, 2), view(2, 2)), std::max(texels.x(), texels.y()) });
                }
                if (key.second != nullptr)
                {
                    // A named main camera owns slice zero.
                    if (drawn != 0 || key.second == mPrepassCamera || mPrepassCamera == nullptr)
                        drawViews.emplace_back(drawn, record.mViewIndex);
                    else if (vk.mViewSlices.size() < Clockwork::sOnDemandViews)
                    {
                        drawViews.emplace_back(Clockwork::sOnDemandViewBase + vk.mViewSlices.size(), record.mViewIndex);
                        vk.mViewSlices.push_back({ key.second, record.mViewIndex });
                    }
                    else if (!std::exchange(vk.mDroppedSlices, true))
                        Log(Debug::Warning)
                            << "The GPU scene dropped views past " << Clockwork::sOnDemandViews << " slices";
                    // No prepass runs there: fading statics draw apart.
                    const std::size_t slice = drawViews.empty() ? 0 : drawViews.back().first;
                    if (!drawViews.empty() && drawViews.back().second == record.mViewIndex
                        && (slice == Clockwork::sReflectionView || slice >= Clockwork::sOnDemandViewBase))
                    {
                        views.back().mMeta[3] |= sViewSplitsFades;
                        vk.mSplitViews |= std::uint64_t{ 1 } << record.mViewIndex;
                    }
                }
                vk.mLightSlices.emplace_back();
                if (key.second == mPrepassCamera)
                {
                    lightView = true;
                    vk.mLightView = record.mViewIndex;
                    cluster = std::move(record.mCluster);
                }
                else
                {
                    appendLights(record.mViewIndex, record.mCluster, 0);
                    if (key.second != nullptr && drawn == Clockwork::sReflectionView)
                    {
                        reflection = std::move(record.mCluster);
                        reflectionView = record.mViewIndex;
                    }
                    else if (!vk.mViewSlices.empty() && vk.mViewSlices.back().mCamera == key.second)
                        viewClusters.push_back(std::move(record.mCluster));
                }
                skins.insert(skins.end(), std::make_move_iterator(record.mSkins.begin()),
                    std::make_move_iterator(record.mSkins.end()));
                record.mSkins.clear();
                for (DynamicInstance& instance : record.mDynamic)
                {
                    if (instance.mKind != GpuKind::Transform || instance.mBucket >= mBuckets.size()
                        || mBuckets[instance.mBucket].mOrder == BinOrder::State || instance.mMesh >= mMeshes.size())
                        continue;
                    osg::ref_ptr<const osg::Geometry> geometry;
                    if (!mMeshes[instance.mMesh].mGeometry.lock(geometry))
                        continue;
                    const auto& bound = geometry->getBound();
                    if (!bound.valid())
                        continue;
                    const osg::Vec3d relative = osg::Vec3d(bound.center()) * instance.mWorld;
                    const osg::Vec2d centre(relative.x() + record.mOrigin.x(), relative.y() + record.mOrigin.y());
                    double stretch = 0.0;
                    for (int row = 0; row < 3; ++row)
                        for (int col = 0; col < 2; ++col)
                            stretch += static_cast<double>(instance.mWorld(row, col)) * instance.mWorld(row, col);
                    // The Frobenius norm bounds shear and nonuniform scales.
                    stretch = std::sqrt(stretch);
                    const double extent = (osg::Vec3d(bound.center()).length() + bound.radius()) * stretch;
                    const double rounding = 1.0
                        + 16.0 * std::numeric_limits<float>::epsilon()
                            * (extent + std::abs(instance.mWorld(3, 0)) + std::abs(instance.mWorld(3, 1))
                                + std::abs(record.mOrigin.x()) + std::abs(record.mOrigin.y()));
                    const double radius = bound.radius() * stretch + rounding;
                    instance.mLocalSlots = std::any_of(
                        vk.mLocalReceivers.begin(), vk.mLocalReceivers.end(), [&](const osg::Vec3f& receiver) {
                            const osg::Vec2d delta = centre - osg::Vec2d(receiver.x(), receiver.y());
                            const double reach = radius + receiver.z();
                            return !(delta.length2() > reach * reach);
                        });
                }
                if (key.second == mPrepassCamera)
                {
                    gatherHeatLocked(record);
                    gatherGlowLocked(record);
                }
                // Indoor cascades cast only actors; the cull added batches.
                if (record.mShadow)
                    for (const DynamicInstance& instance : record.mDynamic)
                        if (instance.mProducer == GpuProducer::Actor && instance.mBatch == nullptr)
                            record.mActorBounds.emplace_back(instance.mCenter, instance.mRadius);
                dynamics.push_back(std::move(record.mDynamic));
                record.mDynamic.clear();
                if (record.mCapture != nullptr)
                    captures.push_back(std::move(record.mCapture));
            }
            // The light view goes last; its copies' masks follow.
            if (lightView)
            {
                maskReserve = cluster.mMasks.empty() ? 0 : Vk::fadedCopies(cluster);
                appendLights(vk.mLightView, cluster, maskReserve);
            }
            mDispatchedViews = static_cast<std::uint32_t>(views.size());
            takePendingWork(work, frame);
            work.mInstanceExtent = sealed != nullptr ? sealed->mInstanceExtent : 0;
            buckets = static_cast<std::uint32_t>(mBuckets.size());
            fresh.swap(mFreshBuckets);
            if (sealed != nullptr)
                rays = std::move(sealed->mRays);
        }

        if (!captures.empty())
            vk.mDevice.mRing->retire([captures = std::move(captures)] {}, vk.pending());

        const std::uint32_t wanted = std::max(buckets, Vk::sCastingRecords);
        if (wanted > vk.mRecordCount
            && vk.grow(vk.mBucket,
                VkDeviceSize{ wanted } * Clockwork::sRecordBytes * Vulkan::sFramesInFlight * Vk::sRecordViews, 0,
                false))
            vk.mRecordCount = static_cast<std::uint32_t>(
                vk.mBucket.mCapacity / (Clockwork::sRecordBytes * Vulkan::sFramesInFlight * Vk::sRecordViews));

        // A failed grow skips this frame; the next one retries.
        const auto skipFrame = [&] {
            std::lock_guard<std::mutex> lock(mMutex);
            for (auto& [key, record] : mViews)
                if (key.first == frame)
                    record.mDispatched = false;
        };
        const bool uploaded = upload(work);
        instanceExtent = work.mInstanceExtent;
        // Lights upload first: the pose pass binds their ranges.
        vk.uploadLights(lightMasks, maskReserve);
        vk.uploadClusters(cluster);
        if (!uploaded || (sealed != nullptr && !formPoses(sealed->mPoses)))
        {
            if (rays != nullptr)
                finishRay(mRayState, *rays, nullptr, false);
            skipFrame();
            return;
        }
        mMaskFrame = cluster.mMaskFrame;
        if (std::exchange(vk.mWantLightTable, false))
        {
            const std::lock_guard<std::mutex> guard(mTableMutex);
            mLightTable = cluster;
        }
        // A zero radius marks the light manager's dummy light.
        if (vk.mCounting)
            vk.mTally.mLights = static_cast<std::uint32_t>(std::count_if(cluster.mLights.begin(), cluster.mLights.end(),
                [](const SceneUtil::PointLight& light) { return light.mRadius > 0.f; }));
        if (rays != nullptr)
        {
            const bool valid = rays->mValid && mRaySupported.load(std::memory_order_relaxed)
                && mSkinSupported.load(std::memory_order_relaxed);
            if (valid && rays->mTasks.empty())
                finishRay(mRayState, *rays, nullptr, true);
            else if (!valid || !runRay(rays))
                finishRay(mRayState, *rays, nullptr, false);
        }
        // The drawn pose deforms after rays.
        applySkin(skins, sealed != nullptr ? sealed->mPoses.mCount : 0, frame);
        // Slab items take no ordered slot.
        std::uint64_t orderedCount = 0;
        for (std::size_t index = 0; index < ordered.size(); ++index)
        {
            const std::vector<OrderedItem>& items = ordered[index];
            orderedCount += index != vk.mSlabView ? items.size()
                                                  : static_cast<std::uint64_t>(std::count_if(items.begin(), items.end(),
                                                      [](const OrderedItem& item) { return item.mSlab == sInvalid; }));
        }
        const bool tables = mWantTables.exchange(false, std::memory_order_relaxed);
        // Nothing a trace reads decides what draws.
        vk.mTracing = mTrace.load(std::memory_order_relaxed) != nullptr && vk.buildReasons(*this);
        vk.mTracedFrame = frame;
        if (orderedCount > std::numeric_limits<std::uint32_t>::max()
            || !vk.resizeViews(static_cast<std::uint32_t>(views.size()), instanceExtent,
                static_cast<std::uint32_t>(orderedCount), tables || vk.mTracing))
        {
            Log(Debug::Error) << "GPU scene dispatch failed";
            skipFrame();
            return;
        }
        vk.mTablesFrame = tables;
        prepareDynamic(dynamics, depthAxes, frame, slot, sealed.get(), ordered);
        bool orderStreamed = false;
        {
            CLOCKWORK_SCOPE("clockwork.scene.order");
            prepareOrder(ordered, vk.mTally.mMainView);
            orderStreamed = streamOrder(ordered);
        }
        if (!orderStreamed)
        {
            Log(Debug::Error) << "GPU order upload failed";
            skipFrame();
            return;
        }
        // The occlusion view seeds the pyramid.
        vk.mSeed.mView = 0;
        CullPass pass = CullPass::Full;
        if (allowOcclusion && mOcclusionEnabled.load(std::memory_order_relaxed) && vk.mRunnable[Vk::StageDownsample])
            for (std::size_t index = 0; index < views.size(); ++index)
                if (views[index].mMeta[1] != 0)
                {
                    vk.mSeed.mView = static_cast<std::uint32_t>(index);
                    pass = CullPass::Seed;
                    break;
                }
        // Only a built pyramid may differ from zero.
        if (pass != CullPass::Seed)
            vk.clearPyramid();
        if (pass == CullPass::Seed && vk.mSeed.mView == 0)
            vk.flagReceivers(views, sunCasters, mainOrigin);
        if (!dispatch(views, instanceExtent, placements, static_cast<std::uint32_t>(orderedCount), pass))
        {
            Log(Debug::Error) << "GPU scene dispatch failed";
            skipFrame();
            return;
        }
        vk.cullClusters(cluster);
        if (reflectionView.has_value())
            vk.cullReflectionLights(reflection, *reflectionView);
        for (std::size_t slice = 0; slice < viewClusters.size(); ++slice)
            vk.cullViewLights(viewClusters[slice], vk.mViewSlices[slice].mView, vk.mViewLights[slice],
                Clockwork::sOnDemandViewBase + slice, "view light set", "gpu.lightcull.views");
        // A draw set carries its view's slices.
        const bool anyDynamic = mDynamicCount.load(std::memory_order_relaxed) != 0;
        for (const auto& [drawn, index] : drawViews)
        {
            vk.mFrameSets[drawn] = vk.writeFrameSet(vk.mInstance, vk.mSkinSource, "scene draw set", drawn, index);
            if (anyDynamic)
                vk.mDynamicSets[drawn]
                    = vk.writeFrameSet(vk.mDynamicInstance, vk.mActorTopology, "scene dynamic set", drawn, index);
        }
        finishFrame();
        vk.mDraws = 0;
        vk.mBlendPrepared = false;
        vk.mPrepassed.assign(buckets, false);
        settlePipelines(fresh, buckets);
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            vk.mTerrainPairReady = true;
            vk.mTerrainPairs.resize(buckets);
            for (std::size_t id = 0; id < buckets; ++id)
            {
                vk.mTerrainPairs[id] = mBuckets[id].mTerrainPair && !mBuckets[id].mFree;
                if (vk.mTerrainPairs[id] && vk.mReadiness[id] != Vk::Readiness::Ready)
                    vk.mTerrainPairReady = false;
            }
        }
        vk.mSkippedOrdered = 0;
        vk.mSkippedProgram = vk.mCompositeSkipped;
        // The draw reads what the dispatches wrote.
        vk.drawBarrier();
    }
}
