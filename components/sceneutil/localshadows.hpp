#ifndef OPENMW_COMPONENTS_SCENEUTIL_LOCALSHADOWS_H
#define OPENMW_COMPONENTS_SCENEUTIL_LOCALSHADOWS_H

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

#include <osg/BoundingBox>
#include <osg/Camera>

#include "lightmanager.hpp"
#include "positionattitudetransform.hpp"

namespace SceneUtil
{
    class RigGeometry;
    class WorldShadowManager;

    /// A slot camera's caster, and the limb it skips.
    struct SlotCaster : osg::Referenced
    {
        const osg::Node* mCaster = nullptr;
        /// Holds the slot's light; null draws the whole caster.
        const osg::Node* mLimb = nullptr;
    };

    /// Whether the node is the limb or lies under it.
    bool withinLimb(const osg::Node* node, const osg::Node& limb);

    /// The light's diffuse luminance, or -1 when it casts nothing.
    float lightLuminance(const LightSource& source, const Light& light);

    /// Whether the rig, or each of its bones, lies there.
    bool withinLimb(const RigGeometry& rig, const osg::Node& limb);

    /// Shadows actors cast from nearby lights.
    class LocalShadowManager
    {
    public:
        static constexpr unsigned int sMaxSlots = 18;
        /// Casters first, blockers second.
        static constexpr unsigned int sPasses = 2;
        static constexpr unsigned int sColumns = 4;
        /// Cells per side of a floor lattice.
        static constexpr int sFloorCells = 16;
        /// A fine lattice, then a wide one.
        static constexpr int sFloorLevels = 2;
        using FloorCells = std::array<std::uint32_t, sFloorCells * sFloorCells / 32>;

        struct Settings
        {
            int mCasters = 6;
            int mMapSize = 512;
            int mLights = 2;
            float mReach = 4096.f;
            float mFloorMargin = 32.f;
            float mDistance = 4096.f;
            bool mBlockers = true;
            bool mExtendedReach = false;
            float mReachMultiplier = 2.f;
            /// World units; zero keeps point shadows.
            float mSourceRadius = 2.f;
            /// The same, for lights an actor holds.
            float mCarriedSourceRadius = 2.f;
        };

        struct Slot
        {
            osg::ref_ptr<PositionAttitudeTransform> mCaster;
            osg::ref_ptr<LightSource> mLight;
            osg::BoundingBox mBounds;
            float mWeight = 0.f;
            float mTarget = 0.f;
            /// Lattices the cells below describe.
            std::array<std::array<int, 3>, sFloorLevels> mFloorKey{};
            std::array<FloorCells, sFloorLevels> mFloorCells{};
            /// True once every cell is tested.
            std::array<bool, sFloorLevels> mFloorKnown{};
            /// A world map already hides this light.
            bool mMapped = false;
            /// The caster's limb that holds the light.
            const osg::Node* mLimb = nullptr;
            /// When the caster took this light.
            double mSince = 0.;
            /// The caster's rank this light holds.
            int mRank = -1;
            /// The caster chose this light last frame.
            bool mHeld = false;
            /// It fades over a hand-over.
            bool mHandover = false;
        };

        /// Mirrors LocalShadowSlot in lib/light/slotmask.glsl.
        struct SlotData
        {
            osg::Matrixf mMatrix;
            /// Depth terms, then texture scale per slope.
            osg::Vec4f mProjection;
            osg::Vec4f mVolume;
            osg::Vec4f mAnchor;
            osg::Vec4f mRect;
            osg::Vec4f mLight;
            /// Constant, linear, quadratic, then source radius.
            osg::Vec4f mAttenuation;
            osg::Vec4f mColor;
            /// Fade, mapped, then the caster's radius and height.
            osg::Vec4f mWeight;
            /// Lattice origin, then cells per unit.
            std::array<osg::Vec4f, sFloorLevels> mFloor;
            /// One bit per cell holding a floor.
            std::array<FloorCells, sFloorLevels> mFloorCells;
            /// The light's world record plus one, zero without a cube.
            osg::Vec4f mWorld;
        };
        static_assert(sizeof(SlotData) == 304);

        LocalShadowManager(LightManager& scene, unsigned int worldMask);

        void configure(const Settings& settings);
        /// Outdoors, later lights are those other actors carry.
        void prepare(bool mode, const osg::Vec3f& eye, unsigned int casterMask, bool outdoors = false);
        /// Null keeps every light in reach.
        void limitToLight(const LightSource* light);
        void clearCasters();
        void addCaster(PositionAttitudeTransform* caster, bool player = false);
        void setGpuNode(osg::Node* node);
        /// Null renders the whole scene.
        void setBlockerScene(osg::Node* node);
        /// Props cast nothing, so they block nothing.
        void setBlockerMask(unsigned int mask);
        unsigned int getBlockerMask() const { return mBlockerMask; }
        /// Another world space holds other floors.
        void clearFloors();
        using VisibilityTest = std::function<bool(const osg::Vec3f& from, const osg::Vec3f& to)>;
        void setVisibilityTest(VisibilityTest test);
        /// Its maps hide lights the slots share.
        void setWorldShadows(const WorldShadowManager* world);
        /// Names of limbs that cast nothing into lights they hold.
        void setLimbRoots(std::vector<std::string> names);
        void update(unsigned int frame, double time);
        /// Culls the slot cameras once per frame.
        void cullSlots(osgUtil::CullVisitor& cv, osg::StateSet& casting, osg::StateSet& bin);

        bool getMode() const { return mMode; }
        int getSlotCount() const { return mSlotCount; }
        const Settings& getSettings() const { return mSettings; }
        const std::array<Slot, sMaxSlots>& getSlots() const { return mSlots; }
        const std::array<SlotData, sMaxSlots>& getSlotData(unsigned int frame) const
        {
            return mFrames[frame % 2].mData;
        }
        /// The frame that fitted this data.
        unsigned int getSlotFrame(unsigned int frame) const { return mFrames[frame % 2].mFitFrame; }
        int getAtlasWidth() const { return mSettings.mMapSize * static_cast<int>(sColumns); }
        int getAtlasHeight() const { return mSettings.mMapSize * getAtlasRows(); }
        int getAtlasRows() const;

    private:
        struct Caster
        {
            osg::ref_ptr<PositionAttitudeTransform> mNode;
            float mDistance = 0.f;
            bool mPlayer = false;
        };

        struct Frame
        {
            std::array<std::array<osg::ref_ptr<osg::Camera>, sPasses>, sMaxSlots> mCameras;
            std::array<SlotData, sMaxSlots> mData{};
            unsigned int mFitFrame = ~0u;
            unsigned int mCullFrame = ~0u;
            bool mBuilt = false;
        };

        void createFrame(Frame& frame);
        float slotReach(const Slot& slot) const;
        void fitSlot(Frame& frame, unsigned int index);
        void fitFloor(Slot& slot, SlotData& data);
        const osg::Node* carryingLimb(const LightSource& light, const osg::Node& caster) const;

        osg::ref_ptr<LightManager> mScene;
        osg::ref_ptr<osg::Node> mGpuNode;
        osg::ref_ptr<osg::Node> mBlockerScene;
        unsigned int mBlockerMask;
        unsigned int mCasterMask = 0;
        int mSlotCount = 0;
        Settings mSettings;
        bool mMode = false;
        bool mOutdoors = false;
        const LightSource* mOnlyLight = nullptr;
        std::vector<std::string> mLimbRoots;
        double mTime = 0.;
        osg::Vec3f mEye;
        std::vector<Caster> mCasters;
        struct Sight
        {
            const LightSource* mLight;
            const osg::Node* mCaster;
            unsigned int mFrame;
            bool mVisible;
        };
        struct LightCandidate
        {
            LightSource* mSource;
            osg::Vec3f mPosition;
            float mRadius;
            float mLuminance;
            float mConstant;
            float mLinear;
            float mQuadratic;
        };
        std::vector<LightCandidate> mCandidates;
        void collectCandidates(unsigned int frame);
        float candidateScore(const LightCandidate& light, const osg::BoundingBox& caster) const;
        VisibilityTest mVisible;
        const WorldShadowManager* mWorldShadows = nullptr;
        std::vector<Sight> mSights;
        bool testSight(const osg::Vec3f& from, const osg::BoundingBox& caster) const;
        bool lightSees(const LightSource& light, const osg::Vec3f& from, const osg::Node& caster,
            const osg::BoundingBox& bounds, unsigned int frame);
        /// Whether a lattice cell holds a floor.
        std::unordered_map<std::uint64_t, bool> mFloors;
        int mFloorRays = 0;
        std::vector<LightManager::LightSourceBound> mLights;
        std::array<Slot, sMaxSlots> mSlots;
        std::array<Frame, 2> mFrames;
    };

    /// Planes a slot's receiver volume takes.
    inline constexpr std::size_t sSlotPlanes = 6;

    /// World planes of the receiver volume.
    /// @param slack Extra world units outward.
    std::array<osg::Vec4f, sSlotPlanes> slotPlanes(const LocalShadowManager::SlotData& slot, float slack);

    /// One segment of an actor, occluding ambient.
    struct ActorCapsule
    {
        /// World start, then the radius.
        osg::Vec4f mFrom;
        /// World end, then the weight.
        osg::Vec4f mTo;
    };
    static_assert(sizeof(ActorCapsule) == 32);

    /// Capsules one actor stands on.
    inline constexpr std::size_t sActorCapsules = 3;

    /// Torso and legs, or a low body.
    /// @param halfExtents The actor's collision box.
    std::array<ActorCapsule, sActorCapsules> actorCapsules(
        const osg::Vec3f& feet, const osg::Quat& facing, const osg::Vec3f& halfExtents, float weight);
}

#endif
