#ifndef OPENMW_COMPONENTS_SCENEUTIL_PARTICLESIMULATION_H
#define OPENMW_COMPONENTS_SCENEUTIL_PARTICLESIMULATION_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

#include <osg/Matrixf>
#include <osg/Vec3f>
#include <osg/Vec4f>

namespace osgParticle
{
    class Particle;
}

namespace SceneUtil
{
    struct ParticleState
    {
        osg::Vec4f mPositionAge;
        osg::Vec4f mVelocityLife;
        osg::Vec4f mAngleAlive;
        osg::Vec4f mAngularVelocity;
        osg::Vec4f mPreviousPosition;
        osg::Vec4f mPreviousAngle;
        osg::Vec4f mSizeAlpha;
        osg::Vec4f mColorStart;
        osg::Vec4f mColorEnd;
        osg::Vec4f mColor;
        osg::Vec4f mCurrent;
        osg::Vec4f mTiles;
        osg::Vec4f mTexCoords;
    };
    static_assert(sizeof(ParticleState) == 208);

    struct ParticleSnapshot
    {
        std::vector<ParticleState> mStates;
        std::vector<std::uint32_t> mFree;
    };

    struct alignas(16) ParticleSlots
    {
        std::uint32_t mUsed = 0;
        std::uint32_t mFreeCount = 0;
        std::uint32_t mPadding[2]{};
    };
    static_assert(sizeof(ParticleSlots) == 16);

    struct ParticleInitial
    {
        std::span<ParticleState> mStates;
        std::span<std::uint32_t> mFree;
        ParticleSlots mSlots{};
    };

    ParticleState packParticle(const osgParticle::Particle& particle);
    osgParticle::Particle unpackParticle(const ParticleState& state, const osgParticle::Particle& source);

    enum class ParticleAction : std::uint32_t
    {
        Spawn,
        Update,
        GrowFade,
        Gravity,
        // Color headers precede four-key payload steps.
        Color,
        Bomb,
        PlanarCollision,
        SphereCollision,
        Emit,
        Clear,
        SpawnVertices,
        Wrap,
        WeatherAlpha,
        SpawnRain,
    };

    struct ParticleStep
    {
        ParticleAction mAction = ParticleAction::Update;
        // Update uses count for sorting and transform for depth.
        std::uint32_t mCount = 0;
        std::uint32_t mSeed = 0;
        float mDt = 0.f;
        osg::Matrixf mTransform;
        osg::Vec4f mBoxMin;
        osg::Vec4f mBoxMax;
        osg::Vec4f mDirection;
        osg::Vec4f mSpeedLife;
        ParticleState mTemplate;
    };
    static_assert(sizeof(ParticleStep) == 352);

    struct ParticleBatch
    {
        std::uint64_t mFirst = 0;
        std::vector<ParticleStep> mSteps;
        std::uint64_t mBirths = 0;
    };

    class ParticleSimulation
    {
    public:
        explicit ParticleSimulation(unsigned int capacity, unsigned int occupied = 0)
            : mCapacity(capacity)
            , mRoomOccupied(occupied)
        {
        }

        unsigned int getCapacity() const { return mCapacity; }
        std::uint64_t lastBirth() const { return mLastBirth; }
        bool canSpawn(std::uint64_t count) const;
        bool setRoom(std::uint64_t end, std::uint64_t births, unsigned int occupied);
        void reserveSteps(std::size_t count);
        void addPacket(std::span<const ParticleStep> rows, std::uint64_t births = 0);
        void addStep(const ParticleStep& step);
        void addVertices(const ParticleStep& step, std::span<const osg::Vec3f> vertices);
        ParticleBatch seal();
        void complete(std::uint64_t end);
        std::function<ParticleSnapshot()> mReadback;
        std::function<void()> mHandoff;

    private:
        unsigned int mCapacity;
        unsigned int mRoomOccupied;
        std::uint64_t mRoomEnd = 0;
        std::uint64_t mRoomBirths = 0;
        std::uint64_t mBirths = 0;
        // Particle locks own commands; GPU completion advances the sequence.
        std::uint64_t mFirst = 0;
        std::uint64_t mLastBirth = 0;
        std::vector<ParticleStep> mSteps;
        std::atomic<std::uint64_t> mCompleted{ 0 };
    };
}

#endif
