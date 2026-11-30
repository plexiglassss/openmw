#ifndef OPENMW_MWRENDER_CLOCKWORK_SCENE_SCENEDEVICE_H
#define OPENMW_MWRENDER_CLOCKWORK_SCENE_SCENEDEVICE_H

#include <components/sceneutil/farshadow.hpp>
#include <components/sceneutil/localshadows.hpp>
#include <components/sceneutil/worldshadows.hpp>
#include <components/shader/spirvcompiler.hpp>
#include <components/vulkan/bindings.hpp>
#include <components/vulkan/device.hpp>

#include "../../skyutil.hpp"
#include "weatherlight.hpp"

#include <osg/Camera>
#include <osg/Matrixd>
#include <osg/Matrixf>
#include <osg/Vec2f>
#include <osg/Vec3f>
#include <osg/Vec4f>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Vulkan
{
    class FrameRing;
    class Images;
    class Layouts;
    class PipelineCache;
    class Set1;
}

namespace MWRender::Clockwork
{
    class FrameDriver;

    /// What the renderer lends the scene device.
    struct SceneDevice
    {
        FrameDriver* mDriver = nullptr;
        Vulkan::Device* mDevice = nullptr;
        Vulkan::FrameRing* mRing = nullptr;
        Vulkan::Layouts* mLayouts = nullptr;
        Vulkan::Images* mImages = nullptr;
        Vulkan::Set1* mSet = nullptr;
        Vulkan::PipelineCache* mCache = nullptr;
        std::filesystem::path mCachePath;
        Shader::SpirvTarget mTarget = Shader::SpirvTarget::Vulkan14;
    };

    /// What a frame is for.
    enum class FrameKind
    {
        Game,
        /// Skipped rather than kept waiting for an image.
        Loading,
        /// Queues the scene's pipelines; nothing is presented.
        Discover,
    };

    /// How a draw takes a pipeline it lacks.
    enum class PipelineMode
    {
        /// Builds it on the calling thread.
        Build,
        /// Queues it and skips every draw.
        Defer,
        /// Queues it; the bucket waits out of the view.
        Async,
        /// Queues missing pipelines and reports readiness without drawing.
        Probe,
    };

    /// What the classic path sets per frame.
    struct SceneState
    {
        /// The sun position is in world space.
        osg::Vec4f mSunPosition;
        osg::Vec4f mSunDiffuse;
        osg::Vec4f mSunAmbient;
        osg::Vec4f mSunSpecular;
        osg::Vec4f mFogColour;
        osg::Vec4f mUnderwaterFogColour;
        /// Haze tint and strength; negative is off.
        osg::Vec4f mAerial{ 0.f, 0.f, 0.f, -1.f };
        /// What the sun flash and glare test for occlusion.
        std::optional<SunDisc> mSun;
        osg::Vec3f mPlayerPos;
        /// The main camera's eye in world space.
        osg::Vec3d mLodEye;
        /// Shared location-rendering profile flags, bits 0 through 6.
        std::uint32_t mLocationProfileFlags = 0;
        float mFogStart = 0;
        float mFogEnd = 0;
        float mUnderwaterFogStart = 0;
        float mUnderwaterFogEnd = 0;
        float mNear = 0;
        float mFar = 0;
        float mSkyBlendingStart = 0;
        float mWindSpeed = 0;
        float mWaterHeight = 0;
        float mDeltaFrameTime = 0;
        /// Clear air's visibility in perceived metres.
        float mVisibility = 40000;
        /// Fog height falloff, wisp amplitude, sky light and storm share.
        osg::Vec4f mFogGloom;
        /// Each wisp band's offset in tiles, and its inverse tile.
        std::array<osg::Vec4f, 3> mFogDrift{};
        /// Wind direction, and storm sheets' stretch across it.
        osg::Vec4f mFogWind{ 0.f, 1.f, 0.f, 0.f };
        /// The sky's sun direction, and its disc through storm dust.
        osg::Vec4f mFogSun{ 0.f, 0.f, 1.f, 0.f };
        /// Cloud shadows and the sky's light on surfaces.
        WeatherLightState mWeather;
        bool mWaterEnabled = false;
        /// The scene root draws polygons as edges.
        bool mWireframe = false;
        bool mWireframeDepth = false;
        PipelineMode mPipelines = PipelineMode::Build;
    };

    enum class DrawPhase
    {
        All,
        BeforeResolve,
        AfterResolve,
        /// The first person bin over its depth.
        FirstPerson,
        /// Opaque depth laid down before shading.
        Prepass,
        /// The occluders the pyramid comes from.
        PrepassSeed,
        /// The distortion bin into its own target.
        Distortion,
        /// Blended depth for post, as the classic post-pass.
        TransparentDepth,
    };

    /// Draws up to the layers' composite, then past it.
    enum class LayerPart
    {
        Whole,
        Before,
        After,
    };

    /// What a casting pass rasterises with.
    struct ShadowCasting
    {
        float mOffsetFactor = 0;
        float mOffsetUnits = 0;
        bool mFrontFaceCulling = false;
        /// Perspective maps clip at the eye.
        bool mClamp = true;

        bool operator==(const ShadowCasting&) const = default;
    };

    /// The main view's passes, for pipelines requested early.
    struct PassProfile
    {
        VkFormat mColourFormat = VK_FORMAT_UNDEFINED;
        VkFormat mDepthFormat = VK_FORMAT_UNDEFINED;
        VkFormat mNormalsFormat = VK_FORMAT_UNDEFINED;
        /// Undefined while no cascade casts.
        VkFormat mShadowFormat = VK_FORMAT_UNDEFINED;
        /// Undefined without a distortion pass.
        VkFormat mDistortionFormat = VK_FORMAT_UNDEFINED;
        VkSampleCountFlagBits mSamples = VK_SAMPLE_COUNT_1_BIT;
        VkSampleCountFlagBits mFirstPersonSamples = VK_SAMPLE_COUNT_1_BIT;
        VkSampleCountFlagBits mPostDepthSamples = VK_SAMPLE_COUNT_1_BIT;
        ShadowCasting mCasting;
        bool mPrepass = false;
        /// The prepass writes the slot surface too.
        bool mSlotSurface = false;
        bool mWireframe = false;
        /// Blended depth for post, as the classic post-pass.
        bool mPostDepth = false;

        bool operator==(const PassProfile&) const = default;
    };

    /// Undefined where blockers keep depth: float colour cannot blend.
    inline VkFormat blockerFormat(const Vulkan::VulkanCaps& caps)
    {
        return caps.mFloatBlend ? VK_FORMAT_R32_SFLOAT : VK_FORMAT_UNDEFINED;
    }

    /// The scene targets a post chain reads.
    struct PostWish
    {
        VkFormat mNormalsFormat = VK_FORMAT_UNDEFINED;
        VkFormat mDistortionFormat = VK_FORMAT_UNDEFINED;
        bool mPostDepth = false;

        bool operator==(const PostWish&) const = default;
    };

    /// The cube atlas a world receiver reads.
    struct WorldShadowState
    {
        VkImageView mAtlas = VK_NULL_HANDLE;
        /// False binds placeholders.
        bool mWanted = false;
        /// Moving lights' finer cubes.
        VkImageView mFine = VK_NULL_HANDLE;
        /// Room maps match these; zero builds none.
        std::uint32_t mLayers = 0;
        std::uint32_t mFineLayers = 0;
    };

    /// A cube whose faces redrew, for its room map.
    struct WorldRoomJob
    {
        /// Its first face's layer, without the fine bit.
        std::uint32_t mLayer = 0;
        /// One bit per empty face.
        std::uint32_t mOpen = 0;
        float mDepthScale = 0.f;
        float mDepthBias = 0.f;
        bool mFine = false;
    };

    /// Cascade depth the soft sun receiver reads.
    struct SunCascadeState
    {
        std::array<VkImageView, Vulkan::Bindings::sShadowCascades> mDepth{};
        /// The nearest world surface behind each cascade's casters.
        std::array<VkImageView, Vulkan::Bindings::sShadowCascades> mBlockers{};
        /// Blocker passes attach the casters read-only.
        bool mBlockerColour = false;
        /// The far sun map, once one is whole.
        VkImageView mFar = VK_NULL_HANDLE;
        /// The map it replaced, while that fades out.
        VkImageView mFarPrevious = VK_NULL_HANDLE;
        /// View depth past which receivers ignore the cascades.
        float mDistance = std::numeric_limits<float>::max();
        /// World units a receiver's lookup moves along its normal.
        float mNormalOffset = 0.f;
        /// The sun shadow softness setting.
        float mSoftness = 0.f;
        /// Sunlit surfaces bounce: an exterior sun lights them.
        bool mBounce = false;
        /// The GI sun map, once whole; sun rays read it.
        VkImageView mGiSun = VK_NULL_HANDLE;
        /// Main view space to the map's texels and depth.
        osg::Matrixf mGiSpace;
        /// Toward the map's sun, in world space.
        osg::Vec3f mGiToSun;
        /// The colour cells' half drawn with that map.
        std::uint32_t mGiAlbedoHalf = 0;
        /// The eye on that map's ray lattice, in near rays.
        osg::Vec2f mGiEyeRays;
        /// The map it replaced, while sun rays glide off it.
        VkImageView mGiOld = VK_NULL_HANDLE;
        osg::Matrixf mGiOldSpace;
        osg::Vec3f mGiOldToSun;
        osg::Vec2f mGiOldEyeRays;
        /// The new map's share of each ray, rising to one.
        float mGiShare = 1.f;
    };

    /// One cell's horizon angles for its slot.
    struct HorizonTile
    {
        std::uint32_t mSlotX = 0;
        std::uint32_t mSlotY = 0;
        /// Angles, then caster reaches; null clears the slot.
        std::shared_ptr<const std::vector<std::uint8_t>> mAngles;
        /// Ground heights as half floats; null reads zero.
        std::shared_ptr<const std::vector<std::uint16_t>> mGround;
    };

    /// What the distant terrain term uploads.
    struct HorizonFrame
    {
        /// Slots across; zero leaves the term off.
        std::uint32_t mCells = 0;
        std::uint32_t mSamples = 0;
        std::uint32_t mDirections = 0;
        std::vector<HorizonTile> mTiles;
        /// Fade per slot, row-major; empty keeps the last.
        std::vector<std::uint8_t> mReady;
    };

    /// What a frame's receivers read.
    struct LocalShadowState
    {
        std::array<SceneUtil::LocalShadowManager::SlotData, Vulkan::Bindings::sShadowSlots> mSlots{};
        osg::Vec3f mReach{ 1.f, 1.f, 1.f };
        VkImageView mAtlas = VK_NULL_HANDLE;
        /// Layer zero alone, for the blocker peel.
        VkImageView mCaster = VK_NULL_HANDLE;
        float mFloorMargin = 0.f;
        /// World units the receiver offsets by.
        float mNormalOffset = 0.f;
        int mCount = 0;
        /// The frame that fitted these slots.
        unsigned int mFrame = 0;
        bool mBlockers = false;
    };

    /// One sun cascade a drawn view receives.
    struct ShadowCascade
    {
        osg::Matrixf mShadowSpace;
        osg::Matrixf mValidRegion;
        VkImageView mImage = VK_NULL_HANDLE;
    };

    /// One cascade as a capture reports it.
    struct ShadowCapture
    {
        std::vector<std::byte> mDepth;
        osg::Matrixf mShadowSpace;
        osg::Matrixf mValidRegion;
        osg::Matrixd mView;
        osg::Matrixd mProjection;
        std::uint32_t mWidth = 0;
        std::uint32_t mHeight = 0;
        bool mDrawn = false;
    };

    /// The widest a captured target is stored.
    inline constexpr std::uint32_t sTargetWidth = 1280;

    inline constexpr VkFormat sCaptureColourFormat = VK_FORMAT_R16G16B16A16_SFLOAT;

    /// One registered target, as a capture reads it back.
    struct TargetCapture
    {
        std::string mName;
        std::vector<std::byte> mBytes;
        VkFormat mFormat = VK_FORMAT_UNDEFINED;
        VkFormat mSourceFormat = VK_FORMAT_UNDEFINED;
        std::uint32_t mWidth = 0;
        std::uint32_t mHeight = 0;
        /// The size the frame drew it at.
        std::uint32_t mSourceWidth = 0;
        std::uint32_t mSourceHeight = 0;
    };

    /// One slot pass, as recorded.
    struct SlotPassCapture
    {
        std::uint32_t mCommands = 0;
        std::uint32_t mRanges = 0;
        bool mRecorded = false;
        bool mCleared = false;
    };

    /// One slot as a capture reports it.
    struct SlotCapture
    {
        osg::Matrixd mView;
        osg::Matrixd mProjection;
        std::string mCaster;
        /// The caster's limb the slot skips.
        std::string mLimb;
        std::array<SlotPassCapture, Vulkan::Bindings::sShadowPasses> mPasses;
        osg::Vec3f mCasterPosition;
        osg::Vec3f mLightPosition;
        /// Receiver volume: centre and radius.
        osg::Vec4f mVolume;
        /// Depth scale, bias, then the texel slopes.
        osg::Vec4f mProjectionParams;
        int mX = 0;
        int mY = 0;
        int mSize = 0;
        int mLight = 0;
        float mWeight = 0;
        /// Anchor reach the receivers fade past.
        float mReach = 0;
        float mLightRadius = 0;
        float mSourceRadius = 0;
        /// A world cube takes the blockers.
        bool mMapped = false;
        bool mDrawn = false;
        /// World to the slot's atlas cell.
        osg::Matrixf mMatrix;
        /// The cell in atlas texture space.
        osg::Vec4f mRect;
    };

    inline constexpr std::size_t sWorldReadbackBytes = std::size_t{ 32 } * 1024 * 1024;

    /// The last render pass that cleared and drew a face.
    struct WorldFaceWrite
    {
        osg::Matrixf mView;
        osg::Matrixf mProjection;
        double mSimulationTime = 0;
        unsigned int mFrame = 0;
        bool mWritten = false;
        bool mComplete = false;
    };

    struct WorldFaceCapture
    {
        WorldFaceWrite mWrite;
        std::string mTarget;
        std::string mOmitted;
        unsigned int mCube = 0;
        unsigned int mFace = 0;
        unsigned int mLayer = 0;
        bool mFine = false;
    };

    /// The world cubes a capture reports.
    struct WorldCapture
    {
        std::array<SceneUtil::WorldShadowManager::Record, SceneUtil::WorldShadowManager::sRecords> mRecords{};
        std::array<SceneUtil::WorldShadowManager::Status, SceneUtil::WorldShadowManager::sRecords> mStatus{};
        /// Lights in view, small, medium, large.
        std::array<int, 3> mClasses{};
        int mMapped = 0;
        std::vector<WorldFaceCapture> mFaces;
        /// The cube queued as a moving light.
        int mMoved = -1;
        int mFaceSize = 0;
        /// Faces queued, then faces drawn.
        unsigned int mQueued = 0;
        unsigned int mDrawn = 0;
    };

    /// The shadow maps a capture reports.
    struct ShadowState
    {
        WorldCapture mWorld;
        std::array<ShadowCapture, Vulkan::Bindings::sShadowCascades> mCascades;
        std::array<SlotCapture, Vulkan::Bindings::sShadowSlots> mSlots;
        /// Casters first, blockers second.
        std::array<ShadowCapture, Vulkan::Bindings::sShadowPasses> mAtlas;
        float mDistance = 0;
        float mFade = 0;
        float mOffsetFactor = 0;
        float mOffsetUnits = 0;
        /// Receiver parameters of the slot pass.
        osg::Vec3f mLocalReach{ 1.f, 1.f, 1.f };
        float mLocalFloor = 0;
        float mLocalNormalOffset = 0;
        int mLocalCount = 0;
        bool mLocalBlockers = false;
        /// The frame each input came from.
        unsigned int mPacketFrame = 0;
        unsigned int mSlotFrame = 0;
        unsigned int mMaskFrame = 0;
        unsigned int mAtlasFrame = 0;
        unsigned int mImageFrame = 0;
        bool mFrontFaceCulling = false;
        bool mEnabled = false;
    };

    /// One step of the water's ripple simulation.
    struct RippleStep
    {
        /// Emitters in texels, the size in z.
        std::array<osg::Vec4f, 100> mPositions{};
        osg::Vec2f mOffset;
        std::uint32_t mCount = 0;
        float mTime = 0;
        /// False on frames the simulation rests.
        bool mStep = false;
    };

    /// A uniform a view camera's state set names.
    struct ViewUniform
    {
        std::string mName;
        std::array<std::byte, 64> mValue{};
        std::uint32_t mBytes = 0;
    };

    struct DrawPass
    {
        SceneState mScene;
        VkFormat mColourFormat = VK_FORMAT_UNDEFINED;
        VkFormat mDepthFormat = VK_FORMAT_UNDEFINED;
        /// Scene normals, while a post technique reads them.
        VkFormat mNormalsFormat = VK_FORMAT_UNDEFINED;
        VkSampleCountFlagBits mSamples = VK_SAMPLE_COUNT_1_BIT;
        /// The target corner this pass draws into.
        std::int32_t mX = 0;
        std::int32_t mY = 0;
        std::uint32_t mWidth = 0;
        std::uint32_t mHeight = 0;
        double mSimulationTime = 0;
        /// The sky target the fog samples.
        VkImageView mSky = VK_NULL_HANDLE;
        VkImageView mOpaqueDepth = VK_NULL_HANDLE;
        VkImageLayout mOpaqueDepthLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        /// The opaque colour a refracting bucket reads.
        VkImageView mOpaqueColour = VK_NULL_HANDLE;
        /// The water's reflection, drawn this frame.
        VkImageView mReflectionMap = VK_NULL_HANDLE;
        /// The view's clip plane in view space.
        osg::Vec4f mClipPlane;
        /// Block values the view camera overrides.
        std::span<const ViewUniform> mUniforms;
        VkImageView mOrthoDepth = VK_NULL_HANDLE;
        VkImageLayout mOrthoDepthLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        /// First-person depth the heat haze leaves unshifted.
        VkImageView mArmsDepth = VK_NULL_HANDLE;
        VkSampleCountFlagBits mArmsSamples = VK_SAMPLE_COUNT_1_BIT;
        osg::Matrixf mDepthSpace;
        std::array<ShadowCascade, Vulkan::Bindings::sShadowCascades> mShadows;
        /// The far sun map's receiver space.
        osg::Matrixf mFarSpace;
        /// Texel size, depth bias, drawn, and the replaced map's share.
        osg::Vec4f mFarParams;
        /// The replaced far map's receiver space.
        osg::Matrixf mFarPrevious;
        /// Disabled values keep every fragment lit.
        float mShadowDistance = 0.00001f;
        float mShadowFade = 0.f;
        osg::Vec3f mLocalReach{ 1.f, 1.f, 1.f };
        float mLocalFloor = 0.f;
        int mLocalCount = 0;
        /// Lights holding a world cube this frame.
        int mWorldCount = 0;
        bool mLocalBlockers = false;
        /// False when no sun cascade holds a caster.
        bool mSunCasters = true;
        /// The cascade this pass casts into.
        std::optional<unsigned> mShadowMap;
        /// Draws the walls and floors behind a cascade's casters.
        bool mSunBlockers = false;
        /// Receivers this far behind a blocker drop the sun's shadow.
        float mSunBlockerMargin = 0.f;
        /// The atlas slot this pass casts into.
        std::optional<unsigned> mShadowSlot;
        unsigned mShadowPass = 0;
        /// The world camera this pass casts through.
        std::optional<unsigned> mWorldFace;
        /// This pass casts the far sun map.
        bool mFarShadow = false;
        /// This pass casts the GI sun map.
        bool mGiSun = false;
        /// Colour cells this pass's casters write; stride zero writes none.
        std::uint32_t mAlbedoStride = 0;
        std::uint32_t mAlbedoFirst = 0;
        std::uint32_t mAlbedoRow = 0;
        /// The technique fits this after the cull.
        std::optional<osg::Matrixd> mProjection;
        ShadowCasting mCasting;
        const osg::Camera* mCamera = nullptr;
        DrawPhase mPhase = DrawPhase::All;
        /// Nonzero draws one actor's independent GI receiver.
        std::uint32_t mReceiver = 0;
        LayerPart mLayerPart = LayerPart::Whole;
        bool mProjectionCorrected = false;
        bool mPrecipitation = false;
        bool mHasDepthSpace = false;
        /// Draws only the bins below zero.
        bool mSkyOnly = false;
        /// Draws the water's reflection view.
        bool mReflection = false;
        /// Counts visible native water samples without changing depth.
        bool mReflectionProbe = false;
        /// The prepass also writes the slot surface.
        bool mSlotSurface = false;
        /// No live slots: the prepass masks that surface.
        bool mSlotIdle = false;
        /// Prepassed opaque colour reads the slot pass.
        bool mSlotRead = false;
        /// The view matrix mirrors, flipping the winding.
        bool mMirrored = false;
        /// The on-demand slice this pass draws.
        std::optional<unsigned> mViewSlice;
    };

    /// Maps GL clip depth into Vulkan's range.
    inline osg::Matrixd depthCorrection(bool reversed)
    {
        osg::Matrixd matrix;
        matrix(2, 2) = reversed ? -0.5 : 0.5;
        matrix(3, 2) = 0.5;
        return matrix;
    }

    /// A clamped casting pass's constant bias, as 24-bit depth.
    inline double fixedDepthBias(const ShadowCasting& casting)
    {
        // Float depth scales units by the primitive's largest depth.
        return casting.mClamp ? casting.mOffsetUnits / 16777216.0 : 0.0;
    }

    /// Slices: main, rain, cascades, slots, faces, reflection, far, GI, on-demand.
    inline constexpr std::size_t sCascadeViewBase = 2;
    inline constexpr std::size_t sSlotViewBase = sCascadeViewBase + Vulkan::Bindings::sShadowCascades;
    inline constexpr std::size_t sWorldViewBase
        = sSlotViewBase + std::size_t{ Vulkan::Bindings::sShadowSlots } * Vulkan::Bindings::sShadowPasses;
    inline constexpr std::size_t sReflectionView = sWorldViewBase + SceneUtil::WorldShadowManager::sViews;
    inline constexpr std::size_t sFarView = sReflectionView + 1;
    inline constexpr std::size_t sGiSunView = sFarView + 1;
    /// Views drawn on request take these.
    inline constexpr std::size_t sOnDemandViewBase = sGiSunView + 1;
    inline constexpr std::size_t sOnDemandViews = 24;
    inline constexpr std::size_t sDrawViews = sOnDemandViewBase + sOnDemandViews;

    /// lib/light/gialbedo.glsl's colour cells: map halves, then faces.
    inline constexpr std::uint32_t sAlbedoSunSide = 512;
    inline constexpr std::uint32_t sAlbedoSunHalf = sAlbedoSunSide * sAlbedoSunSide;
    inline constexpr std::uint32_t sAlbedoFaceSide = 32;
    inline constexpr std::uint32_t sAlbedoFaceCells = sAlbedoFaceSide * sAlbedoFaceSide;
    inline constexpr std::uint32_t sAlbedoFaces = 2 * sAlbedoSunHalf;
    inline constexpr std::uint32_t sAlbedoFaceSlots = 512;
    /// Atlas faces, then as many cached faces.
    inline constexpr std::uint32_t sAlbedoCells = sAlbedoFaces + 2 * sAlbedoFaceSlots * sAlbedoFaceCells;

    /// gpuscene_voxelinject.comp's near and far sun ray spacing.
    inline constexpr double sSunRaySpacing = 16.;
    inline constexpr double sSunRayFarSpacing = 64.;

    /// The sun rays' lattice axes, as the shader builds them.
    inline std::pair<osg::Vec3d, osg::Vec3d> sunRayAxes(osg::Vec3d toSun)
    {
        toSun.normalize();
        osg::Vec3d right = toSun ^ (std::abs(toSun.z()) < 0.99 ? osg::Vec3d(0., 0., 1.) : osg::Vec3d(1., 0., 0.));
        right.normalize();
        return { right, right ^ toSun };
    }

    /// The anchor nearest the eye that keeps every old ray.
    inline osg::Vec3d moveRayAnchor(const osg::Vec3d& anchor, const osg::Vec3d& eye, osg::Vec3d toSun)
    {
        const auto [right, up] = sunRayAxes(toSun);
        toSun.normalize();
        const osg::Vec3d offset = eye - anchor;
        const auto whole = [&](const osg::Vec3d& axis) {
            return axis * (std::round(offset * axis / sSunRayFarSpacing) * sSunRayFarSpacing);
        };
        return anchor + whole(right) + whole(up) + toSun * (offset * toSun);
    }

    /// The eye's lattice place round an anchor, in near rays.
    inline osg::Vec2f eyeOnRays(const osg::Vec3d& anchor, const osg::Vec3d& eye, const osg::Vec3d& toSun)
    {
        const auto [right, up] = sunRayAxes(toSun);
        const osg::Vec3d offset = eye - anchor;
        return osg::Vec2f(
            static_cast<float>(offset * right / sSunRaySpacing), static_cast<float>(offset * up / sSunRaySpacing));
    }

    /// The water's reflection camera carries this name.
    inline constexpr std::string_view sReflectionCamera = "ReflectionCamera";

    inline std::size_t slotView(std::size_t slot, std::size_t pass)
    {
        return sSlotViewBase + slot * Vulkan::Bindings::sShadowPasses + pass;
    }

    /// The blocker pass reads the caster layer.
    inline bool peeling(std::size_t drawView)
    {
        return drawView >= sSlotViewBase && drawView < sWorldViewBase
            && (drawView - sSlotViewBase) % Vulkan::Bindings::sShadowPasses == 1;
    }

    /// A slice that writes light depth.
    inline bool castingView(std::size_t drawView)
    {
        return drawView >= sCascadeViewBase;
    }

    /// A slice that only writes light depth.
    inline bool lightDepthView(std::size_t drawView)
    {
        return (drawView >= sCascadeViewBase && drawView < sReflectionView) || drawView == sFarView
            || drawView == sGiSunView;
    }

    /// A pass that writes light depth.
    inline bool casting(const DrawPass& pass)
    {
        return pass.mShadowMap.has_value() || pass.mShadowSlot.has_value() || pass.mWorldFace.has_value()
            || pass.mFarShadow || pass.mGiSun;
    }

    /// The uniform slice a pass writes.
    inline std::size_t drawView(const DrawPass& pass)
    {
        if (pass.mViewSlice.has_value())
            return sOnDemandViewBase + *pass.mViewSlice;
        if (pass.mReflection)
            return sReflectionView;
        if (pass.mShadowSlot.has_value())
            return slotView(*pass.mShadowSlot, pass.mShadowPass);
        if (pass.mShadowMap.has_value())
            return sCascadeViewBase + *pass.mShadowMap;
        if (pass.mWorldFace.has_value())
            return sWorldViewBase + *pass.mWorldFace;
        if (pass.mFarShadow)
            return sFarView;
        if (pass.mGiSun)
            return sGiSunView;
        return pass.mPrecipitation ? 1 : 0;
    }

    /// The uniform slice a camera's view writes.
    inline std::size_t drawView(const osg::Camera& camera)
    {
        if (camera.getName() == sReflectionCamera)
            return sReflectionView;
        bool precipitation = false;
        camera.getUserValue("clockworkPrecipitation", precipitation);
        if (precipitation)
            return 1;
        int cascade = -1;
        if (camera.getUserValue("clockworkShadowMap", cascade) && cascade >= 0
            && cascade < static_cast<int>(Vulkan::Bindings::sShadowCascades))
            return sCascadeViewBase + static_cast<std::size_t>(cascade);
        int slot = -1;
        int slotPass = 0;
        if (camera.getUserValue("clockworkShadowSlot", slot) && slot >= 0
            && slot < static_cast<int>(Vulkan::Bindings::sShadowSlots))
        {
            camera.getUserValue("clockworkShadowPass", slotPass);
            return slotView(static_cast<std::size_t>(slot), static_cast<std::size_t>(slotPass));
        }
        int face = -1;
        if (camera.getUserValue("clockworkWorldFace", face) && face >= 0
            && face < static_cast<int>(SceneUtil::WorldShadowManager::sViews))
            return sWorldViewBase + static_cast<std::size_t>(face);
        bool far = false;
        if (camera.getUserValue(SceneUtil::sFarShadowTag, far) && far)
            return sFarView;
        bool gi = false;
        if (camera.getUserValue(SceneUtil::sGiSunTag, gi) && gi)
            return sGiSunView;
        return 0;
    }

    /// The bucket record slice a pass writes.
    inline std::size_t recordView(const DrawPass& pass)
    {
        if (pass.mReflection)
            return 4;
        // Blended buckets never prepass, so they share it.
        if (pass.mPhase == DrawPhase::Prepass || pass.mPhase == DrawPhase::PrepassSeed
            || pass.mPhase == DrawPhase::TransparentDepth)
            return 3;
        if (casting(pass))
            return 2;
        return pass.mPrecipitation ? 1 : 0;
    }
}

#endif
