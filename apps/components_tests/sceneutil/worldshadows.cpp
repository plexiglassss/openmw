#include <components/sceneutil/lightmanager.hpp>
#include <components/sceneutil/localshadows.hpp>
#include <components/sceneutil/worldshadows.hpp>

#include <gtest/gtest.h>

#include <osg/Geode>
#include <osg/Group>
#include <osg/ShapeDrawable>
#include <osg/StateSet>
#include <osgUtil/CullVisitor>
#include <osgUtil/RenderStage>
#include <osgUtil/StateGraph>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <span>
#include <utility>

namespace
{
    using SceneUtil::LightManager;
    using SceneUtil::LightSettings;
    using SceneUtil::LightSource;
    using SceneUtil::WorldShadowManager;

    constexpr float sTangent = 1.032258f;

    TEST(WorldShadowFaces, TangentHoldsTheGuardBand)
    {
        // The band is exactly four texels wide.
        for (int size : { 128, 256, 512, 1024 })
            EXPECT_NEAR(0.5f - 0.5f / SceneUtil::worldFaceTangent(size), 4.f / static_cast<float>(size), 1e-6f);
    }

    TEST(WorldShadowFaces, MeetsOnlyTheFacesASphereTouches)
    {
        const osg::Vec3f origin(0, 0, 0);
        const osg::BoundingSphere above(osg::Vec3f(0, 0, 100), 10.f);
        EXPECT_TRUE(SceneUtil::worldFaceMeets(origin, 512.f, 4, sTangent, above));
        EXPECT_FALSE(SceneUtil::worldFaceMeets(origin, 512.f, 5, sTangent, above));
        EXPECT_FALSE(SceneUtil::worldFaceMeets(origin, 512.f, 0, sTangent, above));
        // Past the reach nothing is met.
        EXPECT_FALSE(SceneUtil::worldFaceMeets(origin, 50.f, 4, sTangent, above));
        // An edge sphere meets both faces.
        const osg::BoundingSphere corner(osg::Vec3f(100, 0, 100), 10.f);
        EXPECT_TRUE(SceneUtil::worldFaceMeets(origin, 512.f, 4, sTangent, corner));
        EXPECT_TRUE(SceneUtil::worldFaceMeets(origin, 512.f, 0, sTangent, corner));
    }

    TEST(WorldShadowBudget, SizesBudgetFromDevice)
    {
        constexpr std::uint64_t gigabyte = std::uint64_t{ 1 } << 30;
        EXPECT_EQ(SceneUtil::worldShadowLights(-1, 24 * gigabyte, true, 2048), 48);
        EXPECT_EQ(SceneUtil::worldShadowLights(-1, 8 * gigabyte, true, 2048), 16);
        // Small cards keep the floor; two spares take records.
        EXPECT_EQ(SceneUtil::worldShadowLights(-1, 2 * gigabyte, true, 2048), 8);
        EXPECT_EQ(SceneUtil::worldShadowLights(-1, 64 * gigabyte, true, 2048), 61);
        // Shared memory says nothing about the device.
        EXPECT_EQ(SceneUtil::worldShadowLights(-1, 64 * gigabyte, false, 2048), 8);
    }

    TEST(WorldShadowBudget, KeepsCubesWithinLayers)
    {
        constexpr std::uint64_t gigabyte = std::uint64_t{ 1 } << 30;
        EXPECT_EQ(SceneUtil::worldShadowLights(-1, 24 * gigabyte, true, 2048), 48);
        EXPECT_EQ(SceneUtil::worldShadowLights(20, 24 * gigabyte, true, 2048), 20);
        // 256 layers hold 39 cubes, two spares and a step.
        EXPECT_EQ(SceneUtil::worldShadowLights(63, 24 * gigabyte, true, 256), 39);
        EXPECT_EQ(SceneUtil::worldShadowLights(-1, 24 * gigabyte, true, 256), 39);
        // At 1024 layers the records leave 61.
        EXPECT_EQ(SceneUtil::worldShadowLights(63, 24 * gigabyte, true, 1024), 61);
    }

    TEST(WorldShadowBudget, SizesFineSlotsFromDevice)
    {
        constexpr std::uint64_t gigabyte = std::uint64_t{ 1 } << 30;
        // One fine cube per 4 GiB.
        EXPECT_EQ(SceneUtil::worldFineSlots(256, 8 * gigabyte, true), 2);
        EXPECT_EQ(SceneUtil::worldFineSlots(512, 12 * gigabyte, true), 3);
        // An RX 580 reports 7936 MiB.
        EXPECT_EQ(SceneUtil::worldFineSlots(256, 7936 * (gigabyte >> 10), true), 2);
        // Small cards keep the floor, large ones the cap.
        EXPECT_EQ(SceneUtil::worldFineSlots(256, 2 * gigabyte, true), 1);
        EXPECT_EQ(SceneUtil::worldFineSlots(256, 24 * gigabyte, true), 4);
        // Shared memory says nothing about the device.
        EXPECT_EQ(SceneUtil::worldFineSlots(256, 64 * gigabyte, false), 1);
        // Faces that fine already need no second atlas.
        EXPECT_EQ(SceneUtil::worldFineSlots(1024, 24 * gigabyte, true), 0);
    }

    TEST(WorldShadowBudget, SizesTheMoverCacheFromDevice)
    {
        constexpr std::uint64_t mebibyte = std::uint64_t{ 1 } << 20;
        // A sixty-fourth of the budget; the 4090 reads 22623 MiB.
        EXPECT_EQ(SceneUtil::worldCacheLayers(1024, 22623 * mebibyte, true, 2048), 88);
        EXPECT_EQ(SceneUtil::worldCacheLayers(512, 22623 * mebibyte, true, 2048), 256);
        EXPECT_EQ(SceneUtil::worldCacheLayers(512, 7680 * mebibyte, true, 2048), 120);
        EXPECT_EQ(SceneUtil::worldCacheLayers(1024, 7680 * mebibyte, true, 2048), 30);
        // Small cards keep 32 MiB, large ones 512 MiB.
        EXPECT_EQ(SceneUtil::worldCacheLayers(1024, 1536 * mebibyte, true, 2048), 8);
        EXPECT_EQ(SceneUtil::worldCacheLayers(1024, 65536 * mebibyte, true, 2048), 128);
        // Within the device's layers.
        EXPECT_EQ(SceneUtil::worldCacheLayers(256, 22623 * mebibyte, true, 200), 200);
        // Shared memory devices leave moving casters out.
        EXPECT_EQ(SceneUtil::worldCacheLayers(512, 22623 * mebibyte, false, 2048), 0);
    }

    /// One face a cull drew.
    struct DrawnFace
    {
        int mLayer = -1;
        bool mFine = false;
        int mSize = 0;
        SceneUtil::FaceContent mContent = SceneUtil::FaceContent::Static;
        SceneUtil::FaceCache mCacheOp = SceneUtil::FaceCache::None;
        int mCache = -1;
    };

    /// Logs the layer of each face culled.
    class LayerLog : public osgUtil::CullVisitor
    {
    public:
        std::vector<int> mLayers;
        std::vector<DrawnFace> mFaces;

        using osgUtil::CullVisitor::apply;
        void apply(osg::Camera& camera) override
        {
            DrawnFace face;
            camera.getUserValue("clockworkWorldLayer", face.mLayer);
            camera.getUserValue("clockworkWorldFine", face.mFine);
            if (const osg::Viewport* viewport = camera.getViewport())
                face.mSize = static_cast<int>(viewport->width());
            face.mContent = SceneUtil::faceContent(camera);
            face.mCacheOp = SceneUtil::faceCache(camera, face.mCache);
            mLayers.push_back(face.mLayer);
            mFaces.push_back(face);
        }
    };

    TEST(WorldShadowBudget, SizesTheAtlasStepFromDevice)
    {
        constexpr std::uint64_t mebibyte = std::uint64_t{ 1 } << 20;
        // 256 MiB on the 4090, ten cubes of 24 MiB.
        EXPECT_EQ(SceneUtil::worldAtlasStep(1024, 22623 * mebibyte), 10);
        // A 4 GiB card keeps 64 MiB, two cubes.
        EXPECT_EQ(SceneUtil::worldAtlasStep(1024, 3584 * mebibyte), 2);
        // Small faces take every record at once.
        EXPECT_EQ(SceneUtil::worldAtlasStep(256, 22623 * mebibyte), 64);
        // A cube over the cap still grows by one.
        EXPECT_EQ(SceneUtil::worldAtlasStep(4096, 22623 * mebibyte), 1);
    }

    class WorldShadowsTest : public testing::Test
    {
    protected:
        osg::ref_ptr<LightManager> mManager = new LightManager(LightSettings{}, nullptr);
        WorldShadowManager mShadows{ *mManager, 2 };
        std::vector<osg::ref_ptr<LightSource>> mSources;
        std::vector<osg::Vec3f> mPositions;
        /// Lights object paging registers past the loaded cells.
        std::vector<osg::ref_ptr<LightSource>> mPaged;
        std::vector<osg::BoundingSphere> mCasters;
        /// Casters that came or went.
        std::vector<osg::BoundingSphere> mChanges;
        std::vector<SceneUtil::CasterChange> mMoves;
        unsigned int mRevision = 1;
        unsigned int mDropped = 0;
        unsigned int mFrame = 0;
        /// Seconds a frame takes.
        double mStep = 0.1;
        /// Bounds the mover probe reports.
        std::vector<osg::BoundingSphere> mMovers;
        /// Movers with one drawn part each.
        std::vector<std::pair<osg::BoundingSphere, SceneUtil::WorldPart>> mParted;
        /// The faces the last cull drew.
        std::vector<DrawnFace> mFaces;
        osg::ref_ptr<osg::StateSet> mCasting = new osg::StateSet;
        osg::ref_ptr<osg::StateSet> mBin = new osg::StateSet;

        WorldShadowsTest()
        {
            mManager->update(0);
            mShadows.configure({ .mEnabled = true, .mLights = 2 });
            mShadows.prepare(true, osg::Vec3f());
            mShadows.setCasterScene(new osg::Group);
            mShadows.setCasterProbe([this](const osg::BoundingSphere&, std::vector<osg::BoundingSphere>& out) {
                out.insert(out.end(), mCasters.begin(), mCasters.end());
            });
            mShadows.setChangeProbe([this](unsigned int since, std::vector<SceneUtil::CasterChange>& out) {
                if (since != 0 && since < mDropped)
                    out.push_back({ osg::BoundingSphere(osg::Vec3f(), std::numeric_limits<float>::max()) });
                else if (since != mRevision)
                {
                    for (const osg::BoundingSphere& sphere : mChanges)
                        out.push_back({ sphere });
                    out.insert(out.end(), mMoves.begin(), mMoves.end());
                }
                mChanges.clear();
                mMoves.clear();
                return mRevision;
            });
            mCasters.emplace_back(osg::Vec3f(0, 0, 0), 4096.f);
            mShadows.setMoverProbe(
                [this](std::vector<SceneUtil::MovingCaster>& out, std::vector<SceneUtil::WorldPart>& parts) {
                    for (const osg::BoundingSphere& sphere : mMovers)
                        out.push_back({ sphere });
                    for (const auto& [sphere, part] : mParted)
                    {
                        out.push_back({ sphere, static_cast<std::uint32_t>(parts.size()), 1 });
                        parts.push_back(part);
                    }
                });
        }

        LightSource* addLight(float brightness, const osg::Vec3f& position, float radius = 256.f)
        {
            osg::ref_ptr<LightSource> source = new LightSource;
            source->setLight(SceneUtil::Light{});
            source->setRadius(radius);
            for (unsigned int frame = 0; frame < 2; ++frame)
                source->getLight(frame)->setDiffuse(osg::Vec4f(brightness, brightness, brightness, 1));
            mSources.push_back(source);
            mPositions.push_back(position);
            return source;
        }

        /// Updates without culling the queued faces.
        void updateOnly()
        {
            ++mFrame;
            mManager->update(mFrame);
            for (std::size_t i = 0; i < mSources.size(); ++i)
                mManager->addLight(mSources[i], osg::Matrixf::translate(mPositions[i]), mFrame);
            for (const osg::ref_ptr<LightSource>& paged : mPaged)
                mManager->addDistantBound(paged, osg::BoundingSphere(osg::Vec3f(300, 0, 0), 256.f), mFrame);
            mShadows.update(mFrame, mFrame * mStep);
        }

        /// Returns the layers this frame drew.
        std::vector<int> advance()
        {
            updateOnly();
            osg::ref_ptr<LayerLog> cull = new LayerLog;
            cull->setTraversalNumber(mFrame);
            cull->setStateGraph(new osgUtil::StateGraph);
            cull->setRenderStage(new osgUtil::RenderStage);
            mShadows.cullFaces(*cull, *mCasting, *mBin);
            mFaces = cull->mFaces;
            return cull->mLayers;
        }

        /// Frames enough for every face.
        void settle(int frames = 12)
        {
            for (int i = 0; i < frames; ++i)
                advance();
        }

        const WorldShadowManager::Record& record(std::size_t index) const { return mShadows.getRecords()[index]; }

        /// Faces of this light's cube that stand.
        int standing(const LightSource& light) const
        {
            for (const WorldShadowManager::Status& status : mShadows.getStatus())
                if (status.mLight == light.getId())
                    return std::popcount(status.mValid);
            return -1;
        }

        int cube(const LightSource& light) const
        {
            for (std::size_t index = 0; index < mShadows.getStatus().size(); ++index)
                if (mShadows.getStatus()[index].mLight == light.getId())
                    return static_cast<int>(index);
            return -1;
        }

        bool fine(std::size_t index) const { return mShadows.getStatus()[index].mFine; }

        /// The light's cube weight, or zero without one.
        float weight(const LightSource& light) const
        {
            const int index = cube(light);
            return index >= 0 ? record(static_cast<std::size_t>(index)).mWeight : 0.f;
        }

        /// Faces the last cull drew in the fine atlas.
        int fineFaces() const
        {
            return static_cast<int>(std::count_if(mFaces.begin(), mFaces.end(),
                [](const DrawnFace& face) { return face.mFine && face.mSize == SceneUtil::sWorldFineSize; }));
        }

        /// Faces of one cube drawn at the configured size.
        int coarseFaces(int index) const
        {
            return static_cast<int>(std::count_if(mFaces.begin(), mFaces.end(), [&](const DrawnFace& face) {
                return !face.mFine && face.mSize == 256
                    && face.mLayer / static_cast<int>(WorldShadowManager::sFaces) == index;
            }));
        }

        /// Last cull's faces of one layer with this content.
        int drawn(int layer, SceneUtil::FaceContent content) const
        {
            return static_cast<int>(std::count_if(mFaces.begin(), mFaces.end(),
                [&](const DrawnFace& face) { return face.mLayer == layer && face.mContent == content; }));
        }

        /// Overlay draws of one layer over some frames.
        int overlays(int layer, int frames)
        {
            int count = 0;
            for (int i = 0; i < frames; ++i)
            {
                advance();
                count += drawn(layer, SceneUtil::FaceContent::Movers);
            }
            return count;
        }

        void setMovingRate(int rate, int cache = WorldShadowManager::sCacheCap)
        {
            mShadows.configure({ .mEnabled = true, .mLights = 2, .mMovingRate = rate, .mCacheLayers = cache });
        }

        void setBrightness(LightSource& light, float brightness)
        {
            for (unsigned int frame = 0; frame < 2; ++frame)
                light.getLight(frame)->setDiffuse(osg::Vec4f(brightness, brightness, brightness, 1));
        }
    };

    TEST_F(WorldShadowsTest, SkipsLightsUnderTheRadiusFloor)
    {
        addLight(1.f, osg::Vec3f(0, 0, 0), 16.f);
        advance();
        EXPECT_EQ(mShadows.getMapped(), 0);
        addLight(1.f, osg::Vec3f(100, 0, 0), 256.f);
        advance();
        EXPECT_EQ(mShadows.getMapped(), 1);
    }

    TEST_F(WorldShadowsTest, MapsLoadedCellsOnly)
    {
        mManager->setDistantLightsEnabled(true);
        addLight(1.f, osg::Vec3f(600, 0, 0));
        osg::ref_ptr<LightSource> paged = new LightSource;
        paged->setLight(SceneUtil::Light{});
        paged->setRadius(256.f);
        for (unsigned int frame = 0; frame < 2; ++frame)
            paged->getLight(frame)->setDiffuse(osg::Vec4f(4, 4, 4, 1));
        mPaged.push_back(paged);
        settle();
        ASSERT_EQ(mShadows.getMapped(), 1);
        EXPECT_EQ(mShadows.getStatus()[0].mLight, mSources[0]->getId());
    }

    TEST_F(WorldShadowsTest, KeepsCubesThroughTurns)
    {
        mShadows.configure({ .mEnabled = true, .mLights = 16 });
        // Lights all around the player, behind the camera too.
        for (int step = 0; step < 8; ++step)
        {
            const float angle = osg::PI_4f * static_cast<float>(step);
            addLight(1.f, osg::Vec3f(600.f * std::cos(angle), 600.f * std::sin(angle), 0));
        }
        settle(30);
        ASSERT_EQ(mShadows.getMapped(), 8);
        ASSERT_EQ(mShadows.getQueued(), 0u);
        std::vector<int> mapped;
        for (const WorldShadowManager::Status& status : mShadows.getStatus())
            mapped.push_back(status.mLight);
        // A third-person turn swings the camera around the player.
        for (int step = 1; step <= 12; ++step)
        {
            const float angle = osg::PIf * static_cast<float>(step) / 6.f;
            mShadows.prepare(true, osg::Vec3f(250.f * std::cos(angle), 250.f * std::sin(angle), 100.f));
            advance();
            EXPECT_EQ(mShadows.getQueued(), 0u);
        }
        for (std::size_t index = 0; index < mapped.size(); ++index)
            EXPECT_EQ(mShadows.getStatus()[index].mLight, mapped[index]);
    }

    TEST_F(WorldShadowsTest, SpreadsBuriedTests)
    {
        mShadows.configure({ .mEnabled = true, .mLights = 16 });
        int rays = 0;
        mShadows.setVisibilityTest([&rays](const osg::Vec3f&, const osg::Vec3f&) {
            ++rays;
            return true;
        });
        for (int index = 0; index < 12; ++index)
            addLight(1.f, osg::Vec3f(100.f * static_cast<float>(index), 0, 0));
        // A cell load: four lights are tested a frame.
        for (int frame = 1; frame <= 3; ++frame)
        {
            updateOnly();
            EXPECT_EQ(rays, 24 * frame);
            EXPECT_EQ(mShadows.getMapped(), 4 * frame);
        }
        // A held light is never tested again.
        updateOnly();
        EXPECT_EQ(rays, 72);
    }

    TEST_F(WorldShadowsTest, ReachesFartherForCarriedLights)
    {
        mManager->setDistantLightsEnabled(true);
        mManager->setCarriedReachMultiplier(2.f);
        const LightSource* lantern = addLight(1.f, osg::Vec3f(100, 0, 0));
        LightSource* torch = addLight(1.f, osg::Vec3f(-100, 0, 0));
        torch->setCarried(true);
        settle();
        ASSERT_EQ(mShadows.getMapped(), 2);
        for (std::size_t index = 0; index < 2; ++index)
        {
            const WorldShadowManager::Status& status = mShadows.getStatus()[index];
            ASSERT_TRUE(status.mLight == lantern->getId() || status.mLight == torch->getId());
            EXPECT_FLOAT_EQ(status.mReach, status.mLight == torch->getId() ? 512.f : 256.f);
        }
    }

    TEST_F(WorldShadowsTest, KeepsSmallScaleDrift)
    {
        constexpr float radius = 390.25f;
        const osg::Vec3f origin(-22955.498046875f, -14067.4501953125f, 742.9243774414062f);
        mManager->processChangedSettings(1.f, 0.f, 0.f);
        mShadows.prepare(true, origin);
        mCasters = { osg::BoundingSphere(origin, 4096.f) };
        const LightSource* light = addLight(1.f, origin, radius);
        const auto advanceAt = [&](float angle, float scale) {
            ++mFrame;
            mManager->update(mFrame);
            const osg::Matrixf matrix = osg::Matrixf::scale(scale, scale, scale)
                * osg::Matrixf::rotate(angle, osg::Vec3f(0.f, 0.f, 1.f)) * osg::Matrixf::translate(origin);
            mManager->addLight(mSources.front(), matrix, mFrame);
            mShadows.update(mFrame, mFrame * 0.1);
            osg::ref_ptr<LayerLog> cull = new LayerLog;
            cull->setTraversalNumber(mFrame);
            cull->setStateGraph(new osgUtil::StateGraph);
            cull->setRenderStage(new osgUtil::RenderStage);
            mShadows.cullFaces(*cull, *mCasting, *mBin);
        };

        for (unsigned int frame = 0; frame < 12; ++frame)
            advanceAt(0.f, 1.25f);
        ASSERT_EQ(cube(*light), 0);
        ASSERT_EQ(standing(*light), 6);
        ASSERT_FLOAT_EQ(record(0).mWeight, 1.f);
        const float cachedReach = mShadows.getStatus()[0].mReach;
        const float cachedScale = record(0).mDepthScale;
        const float cachedBias = record(0).mDepthBias;

        float least = std::numeric_limits<float>::max();
        float greatest = 0.f;
        for (unsigned int frame = 1; frame <= 32; ++frame)
        {
            SCOPED_TRACE(frame);
            const float scale = 1.25f + static_cast<float>(frame % 2) * 0.001f;
            advanceAt(static_cast<float>(frame) / 32.f, scale);
            std::vector<LightManager::LightSourceBound> lights;
            mManager->getShadowLights(mFrame, osg::BoundingSphere(origin, 4096.f), lights);
            ASSERT_EQ(lights.size(), 1u);
            ASSERT_EQ(lights.front().mLightSource.get(), light);
            const float reach = lights.front().mWorldBound.radius() * mManager->getLightRadiusMultiplier(*light);
            least = std::min(least, reach);
            greatest = std::max(greatest, reach);
            EXPECT_EQ(mShadows.getStatus()[0].mReach, cachedReach);
            EXPECT_EQ(record(0).mDepthScale, cachedScale);
            EXPECT_EQ(record(0).mDepthBias, cachedBias);
            ASSERT_EQ(cube(*light), 0);
            EXPECT_FLOAT_EQ(light->getRadius(), radius);
            EXPECT_EQ(record(0).mOrigin, origin);
            EXPECT_NEAR(reach, radius * scale, 0.01f);
            EXPECT_EQ(standing(*light), 6);
            EXPECT_FLOAT_EQ(record(0).mWeight, 1.f);
            EXPECT_EQ(mShadows.getQueued(), 0u);
        }
        EXPECT_LT(least, greatest);
    }

    TEST_F(WorldShadowsTest, RefreshesRadiusAndScale)
    {
        const osg::Vec3f origin(-22955.498046875f, -14067.4501953125f, 742.9243774414062f);
        mManager->processChangedSettings(1.f, 0.f, 0.f);
        mShadows.prepare(true, origin);
        mCasters = { osg::BoundingSphere(origin, 4096.f) };
        LightSource* light = addLight(1.f, origin, 390.25f);
        class ProjectionLog : public osgUtil::CullVisitor
        {
        public:
            std::vector<osg::Matrixf> mProjections;
            using osgUtil::CullVisitor::apply;
            void apply(osg::Camera& camera) override { mProjections.emplace_back(camera.getProjectionMatrix()); }
        };
        const auto advanceScale = [&](float scale) {
            ++mFrame;
            mManager->update(mFrame);
            mManager->addLight(
                light, osg::Matrixf::scale(scale, scale, scale) * osg::Matrixf::translate(origin), mFrame);
            mShadows.update(mFrame, mFrame * 0.1);
            osg::ref_ptr<ProjectionLog> cull = new ProjectionLog;
            cull->setTraversalNumber(mFrame);
            cull->setStateGraph(new osgUtil::StateGraph);
            cull->setRenderStage(new osgUtil::RenderStage);
            mShadows.cullFaces(*cull, *mCasting, *mBin);
            for (const osg::Matrixf& projection : cull->mProjections)
            {
                EXPECT_NEAR(record(0).mDepthScale, (1.f - projection(2, 2)) * 0.5f, 0.000001f);
                EXPECT_NEAR(record(0).mDepthBias, -projection(3, 2) * 0.5f, 0.000001f);
            }
            return cull->mProjections.size();
        };
        for (unsigned int frame = 0; frame < 12; ++frame)
            advanceScale(1.f);
        ASSERT_EQ(standing(*light), 6);
        ASSERT_FLOAT_EQ(record(0).mWeight, 1.f);
        struct Input
        {
            float mRadius;
            float mMultiplier;
            float mScale;
        };
        constexpr std::array<Input, 7> inputs{ {
            { 390.2578125f, 1.f, 1.f },
            { 390.25f, 1.f, 1.f },
            { 390.25f, 1.0000152587890625f, 1.f },
            { 390.25f, 1.f, 1.f },
            { 390.25f, 1.f, 1.01f },
            { 390.25f, 1.f, 1.125f },
            { 390.25f, 1.f, 0.875f },
        } };
        for (const Input& input : inputs)
        {
            SCOPED_TRACE(input.mRadius);
            SCOPED_TRACE(input.mMultiplier);
            SCOPED_TRACE(input.mScale);
            const float previousReach = mShadows.getStatus()[0].mReach;
            light->setRadius(input.mRadius);
            mManager->processChangedSettings(input.mMultiplier, 0.f, 0.f);
            EXPECT_GT(advanceScale(input.mScale), 0u);
            EXPECT_EQ(cube(*light), 0);
            EXPECT_EQ(standing(*light), 0);
            EXPECT_FLOAT_EQ(record(0).mWeight, 0.f);
            EXPECT_NE(mShadows.getStatus()[0].mReach, previousReach);
            EXPECT_NEAR(mShadows.getStatus()[0].mReach, input.mRadius * input.mMultiplier * input.mScale, 0.01f);
            for (unsigned int frame = 0; frame < 12; ++frame)
                advanceScale(input.mScale);
            EXPECT_EQ(standing(*light), 6);
            EXPECT_EQ(record(0).mOpen, 0u);
            EXPECT_FLOAT_EQ(record(0).mWeight, 1.f);
            EXPECT_EQ(advanceScale(input.mScale), 0u);
        }
    }

    TEST_F(WorldShadowsTest, RefreshesResizedCubes)
    {
        mManager->processChangedSettings(3.25f, 0.f, 0.f);
        const LightSource* light = addLight(1.f, osg::Vec3f());
        settle();
        ASSERT_EQ(standing(*light), 6);

        for (float multiplier : { 1.75f, 2.f })
        {
            SCOPED_TRACE(multiplier);
            mManager->processChangedSettings(multiplier, 0.f, 0.f);
            const auto layers = advance();
            ASSERT_FALSE(layers.empty());
            std::uint32_t drawn = 0;
            for (int layer : layers)
                drawn |= 1u << (layer % WorldShadowManager::sFaces);
            EXPECT_EQ(record(0).mOpen, 63u & ~drawn);
            EXPECT_FLOAT_EQ(record(0).mWeight, 0.f);
            settle();
            EXPECT_EQ(standing(*light), 6);
            EXPECT_EQ(record(0).mOpen, 0u);
            EXPECT_FLOAT_EQ(record(0).mWeight, 1.f);
            EXPECT_FLOAT_EQ(mShadows.getStatus()[0].mReach, 256.f * multiplier);
            EXPECT_TRUE(advance().empty());
        }
    }

    TEST_F(WorldShadowsTest, RecountsResizedCubes)
    {
        mCasters = { osg::BoundingSphere(osg::Vec3f(480, 0, 0), 5.f) };
        mManager->processChangedSettings(3.25f, 0.f, 0.f);
        addLight(1.f, osg::Vec3f());
        settle();
        ASSERT_EQ(record(0).mOpen, 62u);

        mManager->processChangedSettings(1.75f, 0.f, 0.f);
        EXPECT_TRUE(advance().empty());
        EXPECT_EQ(record(0).mOpen, 63u);

        mManager->processChangedSettings(2.f, 0.f, 0.f);
        EXPECT_EQ(advance(), std::vector<int>{ 0 });
        EXPECT_EQ(record(0).mOpen, 62u);
        EXPECT_TRUE(advance().empty());
    }

    TEST_F(WorldShadowsTest, SoftensACubeByItsLightsKind)
    {
        mShadows.configure({ .mEnabled = true, .mLights = 2, .mSourceRadius = 1.5f, .mCarriedSourceRadius = 3.f });
        const LightSource* lantern = addLight(1.f, osg::Vec3f(100, 0, 0));
        LightSource* torch = addLight(1.f, osg::Vec3f(-100, 0, 0));
        torch->setCarried(true);
        settle();
        ASSERT_EQ(mShadows.getMapped(), 2);
        const std::array original{ record(0), record(1) };
        for (const osg::Vec2f source :
            { osg::Vec2f(1.5f, 3.f), osg::Vec2f(8.f, 3.f), osg::Vec2f(8.f, 16.f), osg::Vec2f(1.5f, 3.f) })
        {
            mShadows.configure(
                { .mEnabled = true, .mLights = 2, .mSourceRadius = source.x(), .mCarriedSourceRadius = source.y() });
            settle();
            ASSERT_EQ(mShadows.getMapped(), 2);
            for (std::size_t index = 0; index < 2; ++index)
            {
                const int light = mShadows.getStatus()[index].mLight;
                ASSERT_TRUE(light == lantern->getId() || light == torch->getId());
                EXPECT_FLOAT_EQ(record(index).mSource, light == torch->getId() ? source.y() : source.x());
                EXPECT_EQ(record(index).mOrigin, original[index].mOrigin);
                EXPECT_FLOAT_EQ(record(index).mDepthScale, original[index].mDepthScale);
                EXPECT_FLOAT_EQ(record(index).mDepthBias, original[index].mDepthBias);
            }
        }
    }

    TEST_F(WorldShadowsTest, SizesGlowsByRadius)
    {
        mShadows.configure({ .mEnabled = true, .mLights = 6, .mSourceRadius = 2.f, .mCarriedSourceRadius = 3.f });
        // Meshless: bc mushroom 256 and 64, blue coast ref 1024.
        LightSource* glow = addLight(1.f, osg::Vec3f(200, 0, 0), 256.f);
        LightSource* small = addLight(1.f, osg::Vec3f(-200, 0, 0), 64.f);
        LightSource* coast = addLight(1.f, osg::Vec3f(0, 200, 0), 1024.f);
        // A lantern's mesh keeps the fixed source at any radius.
        const LightSource* lantern = addLight(1.f, osg::Vec3f(0, -200, 0), 256.f);
        LightSource* torch = addLight(1.f, osg::Vec3f(0, 0, 200), 256.f);
        for (LightSource* light : { glow, small, coast, torch })
            light->setEmpty(true);
        torch->setCarried(true);
        settle();
        ASSERT_EQ(mShadows.getMapped(), 5);
        const std::array<std::pair<const LightSource*, float>, 5> expected{ { { glow, 8.f }, { small, 2.f },
            { coast, 16.f }, { lantern, 2.f }, { torch, 3.f } } };
        for (const auto& [light, source] : expected)
        {
            const int index = cube(*light);
            ASSERT_GE(index, 0);
            EXPECT_FLOAT_EQ(record(static_cast<std::size_t>(index)).mSource, source) << light->getRadius();
        }
    }

    TEST_F(WorldShadowsTest, SharesSourceWithActors)
    {
        mShadows.configure({ .mEnabled = true, .mLights = 2, .mSourceRadius = 2.f, .mCarriedSourceRadius = 3.f });
        // Meshless, like bc mushroom 256.
        LightSource* glow = addLight(1.f, osg::Vec3f(0, 100, 100));
        glow->setEmpty(true);
        settle();
        const int index = cube(*glow);
        ASSERT_GE(index, 0);
        const float world = record(static_cast<std::size_t>(index)).mSource;
        EXPECT_FLOAT_EQ(world, 8.f);

        SceneUtil::LocalShadowManager actors(*mManager, 2);
        actors.configure({ .mSourceRadius = 2.f, .mCarriedSourceRadius = 3.f });
        actors.prepare(true, osg::Vec3f(), 1);
        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> caster = new SceneUtil::PositionAttitudeTransform;
        caster->setNodeMask(1);
        osg::ref_ptr<osg::Geode> model = new osg::Geode;
        model->addDrawable(new osg::ShapeDrawable(new osg::Box(osg::Vec3f(0, 0, 32), 32, 32, 64)));
        caster->addChild(model);
        actors.addCaster(caster);
        actors.update(mFrame, mFrame * mStep);
        ASSERT_EQ(actors.getSlots()[0].mLight.get(), glow);
        // The actor's shadow softens like the world's.
        EXPECT_FLOAT_EQ(actors.getSlotData(mFrame)[0].mAttenuation.w(), world);
    }

    TEST_F(WorldShadowsTest, DrawsAtMostTheBudgetPerFrame)
    {
        addLight(1.f, osg::Vec3f(0, 0, 0));
        advance();
        EXPECT_EQ(mShadows.getQueued(), 2u);
        advance();
        EXPECT_EQ(mShadows.getQueued(), 2u);
        advance();
        EXPECT_EQ(mShadows.getQueued(), 2u);
        advance();
        // Every face stands, so nothing is drawn.
        EXPECT_EQ(mShadows.getQueued(), 0u);
    }

    TEST_F(WorldShadowsTest, FillsNearestCubesFirst)
    {
        mShadows.configure({ .mEnabled = true, .mLights = 3 });
        // The far light scores highest and takes the first cube.
        const LightSource* far = addLight(20.f, osg::Vec3f(900, 0, 0));
        const LightSource* middle = addLight(4.f, osg::Vec3f(0, 500, 0));
        const LightSource* near = addLight(1.f, osg::Vec3f(0, 0, 100));
        // A capture reads the faces culled before this frame.
        settle(4);
        EXPECT_EQ(standing(*near), 6);
        EXPECT_EQ(standing(*middle), 0);
        EXPECT_EQ(standing(*far), 0);
        settle(3);
        EXPECT_EQ(standing(*middle), 6);
        EXPECT_EQ(standing(*far), 0);
    }

    TEST_F(WorldShadowsTest, FillsEveryCubeAfterACellChange)
    {
        mShadows.configure({ .mEnabled = true, .mLights = 16 });
        const auto ring = [this](float radius) {
            for (int step = 0; step < 16; ++step)
            {
                const float angle = osg::PIf * static_cast<float>(step) / 8.f;
                addLight(1.f, osg::Vec3f(radius * std::cos(angle), radius * std::sin(angle), 0));
            }
        };
        ring(300.f);
        settle(60);
        ASSERT_EQ(mShadows.getMapped(), 16);
        // Through a door, other lights take the cubes.
        mSources.clear();
        mPositions.clear();
        mShadows.clearCubes();
        ring(500.f);
        // Eight views a frame draw 96 faces.
        settle(12);
        ASSERT_EQ(mShadows.getMapped(), 16);
        // This frame reads every face at full weight.
        for (std::size_t index = 0; index < 16; ++index)
        {
            EXPECT_EQ(record(index).mOpen, 0u) << index;
            EXPECT_FLOAT_EQ(record(index).mWeight, 1.f) << index;
        }
        // A later light waits for the dropped cube to fade.
        addLight(8.f, osg::Vec3f(0, 0, 100));
        int later = -1;
        for (int frame = 0; frame < 10 && later < 0; ++frame)
        {
            advance();
            later = cube(*mSources.back());
        }
        ASSERT_GE(later, 0);
        // It fills and fades as before.
        EXPECT_EQ(mShadows.getQueued(), 2u);
        EXPECT_LT(record(later).mWeight, 1.f);
    }

    TEST_F(WorldShadowsTest, EndsTheFillOnceEveryCubeStands)
    {
        mShadows.configure({ .mEnabled = true, .mLights = 4 });
        mShadows.clearCubes();
        for (int index = 0; index < 4; ++index)
            addLight(1.f, osg::Vec3f(200.f * static_cast<float>(index), 300, 0));
        // Twenty-four faces take three frames.
        for (int frame = 0; frame < 3; ++frame)
        {
            EXPECT_TRUE(mShadows.isFilling()) << frame;
            advance();
        }
        EXPECT_FALSE(mShadows.isFilling());
    }

    TEST_F(WorldShadowsTest, EndsAFillWithNothingToDraw)
    {
        mShadows.clearCubes();
        EXPECT_TRUE(mShadows.isFilling());
        advance();
        EXPECT_FALSE(mShadows.isFilling());
    }

    TEST_F(WorldShadowsTest, FillsBesideOneMover)
    {
        addLight(1.f, osg::Vec3f(0, 0, 0));
        // A swinging sign changes one face every frame.
        for (int frame = 0; frame < 12; ++frame)
        {
            ++mRevision;
            mChanges.emplace_back(osg::Vec3f(100, 0, 0), 10.f);
            advance();
        }
        EXPECT_FLOAT_EQ(record(0).mWeight, 1.f);
    }

    TEST_F(WorldShadowsTest, FillsBesideTwoMovers)
    {
        addLight(1.f, osg::Vec3f(0, 0, 0));
        // Two signs change the first two faces every frame.
        for (int frame = 0; frame < 12; ++frame)
        {
            ++mRevision;
            mChanges.emplace_back(osg::Vec3f(100, 0, 0), 10.f);
            mChanges.emplace_back(osg::Vec3f(-100, 0, 0), 10.f);
            advance();
        }
        EXPECT_FLOAT_EQ(record(0).mWeight, 1.f);
    }

    TEST_F(WorldShadowsTest, FillsCubesBeforeRefreshes)
    {
        const LightSource* first = addLight(1.f, osg::Vec3f(0, 0, 0));
        settle();
        ASSERT_EQ(standing(*first), 6);
        const LightSource* second = addLight(1.f, osg::Vec3f(0, 1500, 0));
        // Two moving casters beside the nearer light.
        for (int frame = 0; frame < 4; ++frame)
        {
            ++mRevision;
            mChanges.emplace_back(osg::Vec3f(100, 0, 0), 10.f);
            mChanges.emplace_back(osg::Vec3f(-100, 0, 0), 10.f);
            advance();
        }
        EXPECT_EQ(standing(*second), 6);
        EXPECT_FLOAT_EQ(record(0).mWeight, 1.f);
    }

    TEST_F(WorldShadowsTest, FillsBesideCornerMovers)
    {
        addLight(1.f, osg::Vec3f(0, 0, 0));
        const LightSource* far = addLight(1.f, osg::Vec3f(0, 1500, 0));
        // A sign at a corner changes three faces.
        for (int frame = 0; frame < 12; ++frame)
        {
            ++mRevision;
            mChanges.emplace_back(osg::Vec3f(100, 100, 100), 10.f);
            advance();
        }
        EXPECT_EQ(standing(*far), 6);
        EXPECT_FLOAT_EQ(record(0).mWeight, 1.f);
        EXPECT_FLOAT_EQ(record(1).mWeight, 1.f);
    }

    TEST_F(WorldShadowsTest, RefreshesStaleFacesFairly)
    {
        addLight(1.f, osg::Vec3f(0, 0, 0));
        settle();
        ASSERT_EQ(standing(*mSources[0]), 6);
        std::array<int, WorldShadowManager::sFaces> draws{};
        for (int frame = 0; frame < 2; ++frame)
        {
            ++mRevision;
            mChanges.emplace_back(osg::Vec3f(100, 100, 100), 10.f);
            for (const int layer : advance())
                ++draws.at(static_cast<std::size_t>(layer));
        }
        // Each face the corner meets drew again.
        for (const int face : { 0, 2, 4 })
            EXPECT_GE(draws[face], 1) << face;
        EXPECT_EQ(draws[1] + draws[3] + draws[5], 0);
    }

    TEST_F(WorldShadowsTest, RefreshesImportantCubeFairly)
    {
        mShadows.configure({ .mEnabled = true, .mLights = 3 });
        const LightSource* near = addLight(1.f, osg::Vec3f());
        const osg::Vec3f firstPosition(400, 0, 0);
        const osg::Vec3f secondPosition(-600, 0, 0);
        const LightSource* first = addLight(0.1f, firstPosition);
        const LightSource* second = addLight(0.5f, secondPosition);
        settle(18);
        ASSERT_EQ(standing(*near), 6);
        ASSERT_EQ(standing(*first), 6);
        ASSERT_EQ(standing(*second), 6);

        // Age the far faces before refreshing the important cube.
        for (int frame = 0; frame < 96; ++frame)
            updateOnly();
        ++mRevision;
        mChanges.emplace_back(osg::Vec3f(), 10.f);
        settle(3);

        const int nearCube = cube(*near);
        const int firstCube = cube(*first);
        const int secondCube = cube(*second);
        ASSERT_GE(nearCube, 0);
        ASSERT_GE(firstCube, 0);
        ASSERT_GE(secondCube, 0);
        ASSERT_GT(mShadows.getStatus()[nearCube].mScore, mShadows.getStatus()[firstCube].mScore);
        ASSERT_GT(mShadows.getStatus()[nearCube].mScore, mShadows.getStatus()[secondCube].mScore);
        ASSERT_GT(mShadows.getStatus()[secondCube].mScore, mShadows.getStatus()[firstCube].mScore);

        ++mRevision;
        mChanges.emplace_back(firstPosition, 10.f);
        mChanges.emplace_back(secondPosition, 10.f);
        updateOnly();

        std::vector<int> oldestDraws;
        for (int frame = 0; frame < 2; ++frame)
        {
            ++mRevision;
            mChanges.emplace_back(osg::Vec3f(), 10.f);
            mChanges.emplace_back(firstPosition, 10.f);
            mChanges.emplace_back(secondPosition, 10.f);
            const std::vector<int> layers = advance();
            EXPECT_EQ(layers.size(), WorldShadowManager::sViews);
            EXPECT_EQ(static_cast<unsigned int>(std::count_if(layers.begin(), layers.end(),
                          [&](int layer) { return layer / static_cast<int>(WorldShadowManager::sFaces) == nearCube; })),
                WorldShadowManager::sFaces);
            for (const int layer : layers)
            {
                const int index = layer / static_cast<int>(WorldShadowManager::sFaces);
                if (index == firstCube && std::find(oldestDraws.begin(), oldestDraws.end(), layer) == oldestDraws.end())
                    oldestDraws.push_back(layer);
            }
        }
        // Reserved fairness advances the older far work.
        EXPECT_GE(oldestDraws.size(), 2u);
    }

    TEST_F(WorldShadowsTest, UsesAllStaleViews)
    {
        mShadows.configure({ .mEnabled = true, .mLights = 2 });
        const osg::Vec3f firstPosition(0, 1500, 0);
        const osg::Vec3f secondPosition(0, -1500, 0);
        addLight(1.f, firstPosition);
        addLight(1.f, secondPosition);
        settle();
        std::array<int, 2 * static_cast<std::size_t>(WorldShadowManager::sFaces)> draws{};
        for (int frame = 0; frame < 2; ++frame)
        {
            ++mRevision;
            mChanges.emplace_back(firstPosition, 10.f);
            mChanges.emplace_back(secondPosition, 10.f);
            for (const int layer : advance())
                ++draws.at(static_cast<std::size_t>(layer));
            EXPECT_EQ(mShadows.getQueued(), WorldShadowManager::sViews);
        }
        // Every stale face gets a turn under overload.
        for (std::size_t face = 0; face < draws.size(); ++face)
            EXPECT_GE(draws[face], 1) << face;
    }

    TEST_F(WorldShadowsTest, CapsMovingRefreshViews)
    {
        mShadows.configure({ .mEnabled = true, .mLights = 2 });
        const LightSource* moving = addLight(2.f, osg::Vec3f());
        const osg::Vec3f stillPosition(0, 1500, 0);
        addLight(1.f, stillPosition);
        settle();
        const int movingCube = cube(*moving);
        ASSERT_GE(movingCube, 0);

        ++mRevision;
        mChanges.emplace_back(stillPosition, 10.f);
        mPositions[0].x() += 10.f;
        const std::vector<int> layers = advance();
        EXPECT_EQ(layers.size(), WorldShadowManager::sViews);
        EXPECT_EQ(static_cast<unsigned int>(std::count_if(layers.begin(), layers.end(),
                      [&](int layer) { return layer / static_cast<int>(WorldShadowManager::sFaces) == movingCube; })),
            WorldShadowManager::sFaces);
    }

    TEST_F(WorldShadowsTest, FadesANewCubeIn)
    {
        addLight(1.f, osg::Vec3f(0, 0, 0));
        advance();
        EXPECT_FLOAT_EQ(record(0).mWeight, 0.f);
        settle();
        EXPECT_FLOAT_EQ(record(0).mWeight, 1.f);
        EXPECT_EQ(record(0).mLayer, 0u);
        EXPECT_EQ(record(0).mOpen, 0u);
        EXPECT_GT(record(0).mDepthScale, 1.f);
        // A capture reads the light and score.
        EXPECT_EQ(mShadows.getStatus()[0].mLight, mSources[0]->getId());
        EXPECT_GT(mShadows.getStatus()[0].mScore, 0.f);
        EXPECT_EQ(mShadows.getStatus()[0].mValid, 0x3fu);
        EXPECT_EQ(mShadows.getStatus()[1].mLight, -1);
    }

    TEST_F(WorldShadowsTest, QueuesFacesAgainUntilCulled)
    {
        addLight(1.f, osg::Vec3f(0, 0, 0));
        for (int frame = 0; frame < 12; ++frame)
        {
            updateOnly();
            // The first two faces again: no cull drew them.
            EXPECT_EQ(mShadows.getQueued(), 2u);
            EXPECT_EQ(mShadows.getStatus()[0].mValid, 0u);
            EXPECT_FLOAT_EQ(record(0).mWeight, 0.f);
        }
        EXPECT_FALSE(mShadows.mapsLight(*mSources[0]));
        settle();
        EXPECT_EQ(mShadows.getStatus()[0].mValid, 0x3fu);
        EXPECT_TRUE(mShadows.mapsLight(*mSources[0]));
    }

    TEST_F(WorldShadowsTest, QueuesTheFacesOfADiscardedFrameAgain)
    {
        addLight(1.f, osg::Vec3f(0, 0, 0));
        advance();
        mShadows.discardFrame(mFrame);
        EXPECT_TRUE(mShadows.needsDraw());
        updateOnly();
        // No draw stands for the dropped frame.
        EXPECT_EQ(mShadows.getStatus()[0].mValid, 0u);
        EXPECT_EQ(mShadows.getQueued(), 2u);
        settle();
        EXPECT_EQ(mShadows.getStatus()[0].mValid, 0x3fu);
        EXPECT_FALSE(mShadows.needsDraw());
    }

    TEST_F(WorldShadowsTest, KeepsTheFacesOfARecordedFrame)
    {
        addLight(1.f, osg::Vec3f(0, 0, 0));
        advance();
        mShadows.discardFrame(mFrame - 1);
        updateOnly();
        EXPECT_EQ(mShadows.getStatus()[0].mValid, 0x3u);
    }

    TEST_F(WorldShadowsTest, CountsLightsByRadiusClass)
    {
        addLight(1.f, osg::Vec3f(0, 0, 0), 64.f);
        addLight(1.f, osg::Vec3f(100, 0, 0), 128.f);
        addLight(1.f, osg::Vec3f(200, 0, 0), 512.f);
        advance();
        EXPECT_EQ(mShadows.getClasses(), (std::array<int, 3>{ 1, 1, 1 }));
    }

    TEST_F(WorldShadowsTest, LeavesEmptyFacesOpen)
    {
        mCasters.clear();
        // One caster above the light alone.
        mCasters.emplace_back(osg::Vec3f(0, 0, 100), 10.f);
        addLight(1.f, osg::Vec3f(0, 0, 0));
        settle();
        EXPECT_EQ(record(0).mOpen, ~(1u << 4) & 0x3fu);
        EXPECT_EQ(mShadows.getQueued(), 0u);
    }

    TEST_F(WorldShadowsTest, HoldsALightUntilThreshold)
    {
        mShadows.configure({ .mEnabled = true, .mLights = 1 });
        const LightSource* first = addLight(1.f, osg::Vec3f(0, 0, 0));
        settle(25);
        ASSERT_EQ(mShadows.getMapped(), 1);
        // A brighter light under twice the score.
        const LightSource* second = addLight(9.f, osg::Vec3f(100, 0, 0));
        settle();
        ASSERT_EQ(mShadows.getMapped(), 1);
        EXPECT_GE(cube(*first), 0);
        EXPECT_LT(cube(*second), 0);
        // Twice the score takes it.
        const LightSource* third = addLight(25.f, osg::Vec3f(0, 0, 50));
        settle(15);
        ASSERT_EQ(mShadows.getMapped(), 1);
        ASSERT_GE(cube(*third), 0);
        EXPECT_FLOAT_EQ(record(static_cast<std::size_t>(cube(*third))).mOrigin.z(), 50.f);
    }

    TEST_F(WorldShadowsTest, FadesADroppedCubeOut)
    {
        mShadows.configure({ .mEnabled = true, .mLights = 1 });
        const LightSource* first = addLight(1.f, osg::Vec3f(0, 0, 0));
        settle(25);
        ASSERT_FLOAT_EQ(record(0).mWeight, 1.f);
        // A light 36 times as bright takes a spare cube.
        const LightSource* second = addLight(36.f, osg::Vec3f(100, 0, 0));
        advance();
        EXPECT_EQ(mShadows.getStatus()[0].mLight, first->getId());
        EXPECT_EQ(mShadows.getStatus()[1].mLight, second->getId());
        settle(5);
        EXPECT_GT(record(0).mWeight, 0.f);
        EXPECT_LT(record(0).mWeight, 1.f);
        settle(10);
        EXPECT_EQ(mShadows.getStatus()[0].mLight, -1);
        EXPECT_FLOAT_EQ(record(1).mWeight, 1.f);
    }

    TEST_F(WorldShadowsTest, HoldsCubesWhileWalkingPastLights)
    {
        mShadows.configure({ .mEnabled = true, .mLights = 8 });
        mStep = 1.0 / 60.0;
        // Lanterns and dim lamps line both sides of a street.
        for (int index = 0; index < 20; ++index)
            addLight(index % 2 == 0 ? 1.f : 0.25f,
                osg::Vec3f(200.f * static_cast<float>(index), index % 2 == 0 ? 150.f : -150.f, 100.f));
        // Running at 300 units a second.
        const auto eyeAt = [](int frame) { return osg::Vec3f(-300.f + 5.f * static_cast<float>(frame), 0, 100); };
        mShadows.prepare(true, eyeAt(0));
        settle(150);
        const auto shown = [this] {
            std::vector<std::pair<std::size_t, float>> lights;
            lights.reserve(mSources.size());
            for (std::size_t index = 0; index < mSources.size(); ++index)
                lights.emplace_back(index, weight(*mSources[index]));
            return lights;
        };
        auto before = shown();
        int drops = 0;
        for (int frame = 1; frame <= 600; ++frame)
        {
            const osg::Vec3f eye = eyeAt(frame);
            mShadows.prepare(true, eye);
            advance();
            const auto now = shown();
            for (std::size_t index = 0; index < now.size(); ++index)
            {
                // A light at full weight starts to fade.
                if (before[index].second < 1.f || now[index].second >= 1.f)
                    continue;
                ++drops;
                const float distance = (mPositions[index] - eye).length();
                if (distance >= 600.f)
                    continue;
                // A farther light at full weight keeps its cube.
                for (std::size_t other = 0; other < now.size(); ++other)
                    if (now[other].second >= 1.f)
                    {
                        EXPECT_LT((mPositions[other] - eye).length(), distance)
                            << "frame " << frame << " light " << index << " other " << other;
                    }
            }
            before = now;
        }
        // Ten seconds, at most 0.9 hand-overs a second.
        EXPECT_LE(drops, 9);
    }

    TEST_F(WorldShadowsTest, CrossfadesThroughTheSpareCube)
    {
        mShadows.configure({ .mEnabled = true, .mLights = 1 });
        const LightSource* first = addLight(1.f, osg::Vec3f(0, 0, 0));
        const LightSource* second = addLight(1.f, osg::Vec3f(600, 0, 0));
        mShadows.prepare(true, osg::Vec3f(-100, 0, 0));
        settle(30);
        ASSERT_GE(cube(*first), 0);
        ASSERT_LT(cube(*second), 0);
        ASSERT_FLOAT_EQ(weight(*first), 1.f);
        // The eye steps beside the second light.
        mShadows.prepare(true, osg::Vec3f(600, 50, 0));
        bool both = false;
        for (int frame = 0; frame < 20; ++frame)
        {
            advance();
            // No frame shows neither shadow, none both whole.
            EXPECT_NEAR(weight(*first) + weight(*second), 1.f, 0.01f) << frame;
            both = both || (weight(*first) > 0.f && weight(*second) > 0.f);
        }
        EXPECT_TRUE(both);
        EXPECT_LT(cube(*first), 0);
        EXPECT_FLOAT_EQ(weight(*second), 1.f);
    }

    TEST_F(WorldShadowsTest, CrossfadesTwoHandOversAtOnce)
    {
        mShadows.configure({ .mEnabled = true, .mLights = 2 });
        const LightSource* first = addLight(1.f, osg::Vec3f(0, 0, 0));
        const LightSource* second = addLight(1.f, osg::Vec3f(0, 100, 0));
        const LightSource* third = addLight(1.f, osg::Vec3f(600, 0, 0));
        const LightSource* fourth = addLight(1.f, osg::Vec3f(600, 100, 0));
        mShadows.prepare(true, osg::Vec3f(-100, 50, 0));
        settle(30);
        ASSERT_FLOAT_EQ(weight(*first) + weight(*second), 2.f);
        ASSERT_LT(cube(*third), 0);
        ASSERT_LT(cube(*fourth), 0);
        // The eye steps between the far pair; both hand over.
        mShadows.prepare(true, osg::Vec3f(600, 50, 0));
        bool both = false;
        for (int frame = 0; frame < 20; ++frame)
        {
            advance();
            // Two whole shadows every frame, split between the pairs.
            const float shown = weight(*first) + weight(*second) + weight(*third) + weight(*fourth);
            EXPECT_NEAR(shown, 2.f, 0.02f) << frame;
            both = both
                || (weight(*first) > 0.f && weight(*second) > 0.f && weight(*third) > 0.f && weight(*fourth) > 0.f);
        }
        EXPECT_TRUE(both);
        EXPECT_LT(cube(*first), 0);
        EXPECT_LT(cube(*second), 0);
        EXPECT_FLOAT_EQ(weight(*third), 1.f);
        EXPECT_FLOAT_EQ(weight(*fourth), 1.f);
    }

    TEST_F(WorldShadowsTest, FadesOutADisplacedLightWithoutASuccessor)
    {
        mShadows.configure({ .mEnabled = true, .mLights = 3 });
        for (int index = 0; index < 3; ++index)
            addLight(1.f, osg::Vec3f(0, 100.f * static_cast<float>(index), 0));
        mShadows.prepare(true, osg::Vec3f(0, 100, 0));
        settle(25);
        // Three near lights at once; two spare cubes.
        for (int index = 0; index < 3; ++index)
            addLight(1.f, osg::Vec3f(2000, 100.f * static_cast<float>(index), 0));
        mShadows.prepare(true, osg::Vec3f(2000, 100, 0));
        // Lights of a group of three holding a cube.
        const auto mapped = [this](std::size_t first) {
            int count = 0;
            for (std::size_t index = first; index < first + 3; ++index)
                count += cube(*mSources[index]) >= 0 ? 1 : 0;
            return count;
        };
        advance();
        EXPECT_EQ(mapped(3), 2);
        // Two crossfade; the third waits a hand-over, then fades.
        settle(25);
        EXPECT_EQ(mapped(0), 0);
        for (std::size_t index = 3; index < 6; ++index)
            EXPECT_FLOAT_EQ(weight(*mSources[index]), 1.f) << index;
    }

    TEST_F(WorldShadowsTest, HoldsANewCubeForTheHoldTime)
    {
        mShadows.configure({ .mEnabled = true, .mLights = 1 });
        const LightSource* first = addLight(1.f, osg::Vec3f(0, 0, 0));
        settle(5);
        ASSERT_GE(cube(*first), 0);
        // A far stronger light, within the first light's hold time.
        const LightSource* second = addLight(1.f, osg::Vec3f(600, 0, 0));
        mShadows.prepare(true, osg::Vec3f(600, 50, 0));
        while (mFrame * mStep < 2.)
        {
            advance();
            EXPECT_LT(cube(*second), 0) << mFrame;
            EXPECT_FLOAT_EQ(weight(*first), 1.f) << mFrame;
        }
        settle(3);
        EXPECT_GE(cube(*second), 0);
    }

    TEST_F(WorldShadowsTest, HandsOverAtTheHoldFactor)
    {
        mShadows.configure({ .mEnabled = true, .mLights = 1 });
        addLight(1.f, osg::Vec3f(0, 0, 0));
        const LightSource* second = addLight(1.f, osg::Vec3f(2000, 0, 0));
        settle(30);
        ASSERT_LT(cube(*second), 0);
        // The eye walks from the first light to the second.
        float x = 0.f;
        while (x < 2000.f)
        {
            x += 10.f;
            mShadows.prepare(true, osg::Vec3f(x, 0, 0));
            advance();
            if (cube(*second) >= 0)
                break;
        }
        // Equal lights: the score ratio follows distance plus reach.
        const float ratio = std::pow((x + 256.f) / (2256.f - x), 2.f);
        EXPECT_GE(ratio, 2.f);
        EXPECT_LT(ratio, 2.2f);
    }

    TEST_F(WorldShadowsTest, RanksNearLightsBeforeBrightFarOnes)
    {
        mShadows.configure({ .mEnabled = true, .mLights = 1 });
        // A dim lamp near the eye, a lantern farther off.
        const LightSource* near = addLight(0.25f, osg::Vec3f(150, 0, 0));
        const LightSource* far = addLight(1.f, osg::Vec3f(450, 0, 0));
        settle();
        EXPECT_GE(cube(*near), 0);
        EXPECT_LT(cube(*far), 0);
    }

    TEST_F(WorldShadowsTest, RanksLightsHoldingTheEye)
    {
        mShadows.configure({ .mEnabled = true, .mLights = 1 });
        // Both reach the eye; nearer wins.
        addLight(1.f, osg::Vec3f(200, 0, 0), 512.f);
        addLight(1.f, osg::Vec3f(0, 0, 0), 512.f);
        settle();
        ASSERT_EQ(mShadows.getMapped(), 1);
        EXPECT_FLOAT_EQ(record(0).mOrigin.x(), 0.f);
    }

    TEST_F(WorldShadowsTest, GivesABuriedLightNoCube)
    {
        int rays = 0;
        mShadows.setVisibilityTest([&rays](const osg::Vec3f&, const osg::Vec3f&) {
            ++rays;
            return false;
        });
        addLight(1.f, osg::Vec3f(0, 0, 0));
        settle(3);
        EXPECT_EQ(mShadows.getMapped(), 0);
        // The verdict holds until a caster nearby changes.
        EXPECT_EQ(rays, 6);
        // Four clear rays leave it standing.
        mShadows.setVisibilityTest(
            [](const osg::Vec3f&, const osg::Vec3f& to) { return to.x() != 0.f || to.y() != 0.f; });
        ++mRevision;
        mChanges.emplace_back(osg::Vec3f(0, 0, 20), 5.f);
        settle(2);
        EXPECT_EQ(mShadows.getMapped(), 1);
    }

    /// Hollow boxes, as collision meshes are.
    WorldShadowManager::VisibilityTest boxVisibility(std::vector<osg::BoundingBox> boxes)
    {
        return [boxes = std::move(boxes)](const osg::Vec3f& from, const osg::Vec3f& to) {
            return std::none_of(boxes.begin(), boxes.end(), [&](const osg::BoundingBox& box) {
                float near = 0.f;
                float far = 1.f;
                for (int axis = 0; axis < 3; ++axis)
                {
                    const float step = to[axis] - from[axis];
                    if (std::abs(step) < 1e-6f)
                    {
                        if (from[axis] < box._min[axis] || from[axis] > box._max[axis])
                            return false;
                        continue;
                    }
                    const float a = (box._min[axis] - from[axis]) / step;
                    const float b = (box._max[axis] - from[axis]) / step;
                    near = std::max(near, std::min(a, b));
                    far = std::min(far, std::max(a, b));
                }
                // A ray inside a hollow box meets no face.
                return near <= far && !(box.contains(from) && box.contains(to));
            });
        };
    }

    TEST_F(WorldShadowsTest, IgnoresUndrawnGeometry)
    {
        mShadows.configure({ .mEnabled = true, .mLights = 4 });
        std::vector<osg::BoundingBox> boxes;
        // A wall at x = -10 to -40.
        boxes.emplace_back(-40.f, -400.f, -400.f, -10.f, 400.f, 400.f);
        // A lantern clear of the wall, glass around its flame.
        const LightSource* lantern = addLight(1.f, osg::Vec3f(100, 0, 0));
        boxes.emplace_back(94.f, -6.f, -6.f, 106.f, 6.f, 6.f);
        // A sconce on the wall, its cup under the flame.
        const LightSource* sconce = addLight(1.f, osg::Vec3f(0, 200, 0));
        boxes.emplace_back(-6.f, 194.f, -7.f, 6.f, 206.f, -2.f);
        // A post cages this lantern inside the near plane.
        const LightSource* street = addLight(1.f, osg::Vec3f(100, 300, 0));
        boxes.emplace_back(98.f, 298.f, -2.f, 102.f, 302.f, 2.f);
        // A light sealed in a cavity of the wall.
        addLight(1.f, osg::Vec3f(-25, -200, 0));
        boxes.emplace_back(-37.f, -212.f, -12.f, -13.f, -188.f, 12.f);
        mShadows.setVisibilityTest(boxVisibility(std::move(boxes)));
        settle();
        std::vector<int> mapped;
        for (const WorldShadowManager::Status& status : mShadows.getStatus())
            if (status.mLight >= 0)
                mapped.push_back(status.mLight);
        std::sort(mapped.begin(), mapped.end());
        std::vector<int> expected{ lantern->getId(), sconce->getId(), street->getId() };
        std::sort(expected.begin(), expected.end());
        // The sealed light holds no cube.
        EXPECT_EQ(mapped, expected);
    }

    TEST_F(WorldShadowsTest, ABuriedLightGivesItsRankAway)
    {
        // Only rays around the origin are blocked.
        mShadows.setVisibilityTest([](const osg::Vec3f& from, const osg::Vec3f&) { return from.length2() > 100.f; });
        addLight(3.f, osg::Vec3f(0, 0, 0));
        addLight(2.f, osg::Vec3f(100, 0, 0));
        addLight(1.f, osg::Vec3f(0, 100, 0));
        advance();
        EXPECT_EQ(mShadows.getMapped(), 2);
    }

    TEST_F(WorldShadowsTest, InvalidatesOnlyTheFacesAnEventMeets)
    {
        addLight(1.f, osg::Vec3f(0, 0, 0));
        settle();
        ASSERT_FLOAT_EQ(record(0).mWeight, 1.f);
        ++mRevision;
        mChanges.emplace_back(osg::Vec3f(0, 0, 100), 10.f);
        advance();
        // Only the face it meets is queued.
        EXPECT_EQ(mShadows.getQueued(), 1u);
        advance();
        EXPECT_EQ(mShadows.getQueued(), 0u);
    }

    TEST_F(WorldShadowsTest, KeepsFacesThroughSmallMotion)
    {
        addLight(1.f, osg::Vec3f(0, 0, 0));
        settle();
        ASSERT_EQ(mShadows.getQueued(), 0u);
        // A tenth of a unit, 90 out: 0.41 texels.
        const auto swing = [this] {
            ++mRevision;
            mMoves.push_back({ osg::BoundingSphere(osg::Vec3f(100, 0, 0), 10.f), 0.1f });
            advance();
            return mShadows.getQueued();
        };
        EXPECT_EQ(swing(), 0u);
        EXPECT_EQ(swing(), 0u);
        // The third passes a texel.
        EXPECT_EQ(swing(), 1u);
        // Its draw starts the count again.
        EXPECT_EQ(swing(), 0u);
    }

    TEST_F(WorldShadowsTest, RingOverflowInvalidatesEveryFace)
    {
        addLight(1.f, osg::Vec3f(0, 0, 0));
        settle();
        ASSERT_EQ(mShadows.getQueued(), 0u);
        mRevision += 4;
        mDropped = mRevision;
        advance();
        EXPECT_EQ(mShadows.getQueued(), 6u);
    }

    TEST_F(WorldShadowsTest, DrawsAMovingCubeInOneFrame)
    {
        addLight(1.f, osg::Vec3f(0, 0, 0));
        settle();
        ASSERT_EQ(mShadows.getQueued(), 0u);
        for (int step = 0; step < 3; ++step)
        {
            mPositions[0].x() += 10.f;
            advance();
            EXPECT_EQ(mShadows.getQueued(), 6u);
            EXPECT_EQ(mShadows.getMoved(), 0);
            EXPECT_TRUE(mShadows.getStatus()[0].mMoving);
            // The record names the draw origin.
            EXPECT_FLOAT_EQ(record(0).mOrigin.x(), mPositions[0].x());
            EXPECT_FLOAT_EQ(record(0).mWeight, 1.f);
        }
        // Standing still costs nothing again.
        advance();
        EXPECT_EQ(mShadows.getQueued(), 0u);
        EXPECT_EQ(mShadows.getMoved(), -1);
    }

    TEST_F(WorldShadowsTest, DrawsAMovingLightInTheFineAtlas)
    {
        mShadows.configure({ .mEnabled = true, .mLights = 2, .mFine = 1 });
        addLight(1.f, osg::Vec3f(0, 0, 0));
        settle();
        // A still light keeps the configured size.
        EXPECT_EQ(record(0).mLayer, 0u);
        EXPECT_FALSE(fine(0));
        mPositions[0].x() += 10.f;
        advance();
        // All six faces at once, in the first fine slot.
        EXPECT_EQ(fineFaces(), 6);
        for (const DrawnFace& face : mFaces)
            EXPECT_LT(face.mLayer, static_cast<int>(WorldShadowManager::sFaces));
        EXPECT_EQ(record(0).mLayer, WorldShadowManager::sFineLayer);
        EXPECT_TRUE(fine(0));
        EXPECT_EQ(record(0).mOpen, 0u);
        EXPECT_FLOAT_EQ(record(0).mWeight, 1.f);
        // Standing still keeps the finer faces.
        advance();
        EXPECT_EQ(mShadows.getQueued(), 0u);
        EXPECT_EQ(record(0).mLayer, WorldShadowManager::sFineLayer);
        EXPECT_EQ(record(0).mOpen, 0u);
    }

    TEST_F(WorldShadowsTest, HandsAStillFineSlotToTheNextMover)
    {
        mShadows.configure({ .mEnabled = true, .mLights = 2, .mFine = 1 });
        const LightSource* first = addLight(2.f, osg::Vec3f(0, 0, 0));
        const LightSource* second = addLight(1.f, osg::Vec3f(600, 0, 0));
        settle();
        const int firstCube = cube(*first);
        const int secondCube = cube(*second);
        ASSERT_GE(firstCube, 0);
        ASSERT_GE(secondCube, 0);
        mPositions[0].x() += 10.f;
        advance();
        ASSERT_TRUE(fine(firstCube));
        advance();
        // The second moves; no slot is free.
        mPositions[1].x() += 10.f;
        advance();
        // The still first redraws whole at the configured size.
        EXPECT_EQ(coarseFaces(firstCube), 6);
        EXPECT_EQ(fineFaces(), 0);
        EXPECT_FALSE(fine(firstCube));
        EXPECT_EQ(record(firstCube).mOpen, 0u);
        EXPECT_FLOAT_EQ(record(firstCube).mWeight, 1.f);
        // The second reads its last draw a frame longer.
        EXPECT_FLOAT_EQ(record(secondCube).mOrigin.x(), 600.f);
        EXPECT_EQ(record(secondCube).mOpen, 0u);
        EXPECT_FLOAT_EQ(record(secondCube).mWeight, 1.f);
        // Stopped at once, it still draws whole and fine.
        advance();
        EXPECT_EQ(fineFaces(), 6);
        EXPECT_TRUE(fine(secondCube));
        EXPECT_EQ(record(secondCube).mLayer, WorldShadowManager::sFineLayer);
        EXPECT_FLOAT_EQ(record(secondCube).mOrigin.x(), 610.f);
        EXPECT_EQ(record(secondCube).mOpen, 0u);
        EXPECT_FLOAT_EQ(record(secondCube).mWeight, 1.f);
    }

    TEST_F(WorldShadowsTest, KeepsAMoverCoarseWhileTheFineCubeShows)
    {
        mShadows.configure({ .mEnabled = true, .mLights = 2, .mFine = 1 });
        const LightSource* first = addLight(2.f, osg::Vec3f(0, 0, 0));
        LightSource* second = addLight(1.f, osg::Vec3f(600, 0, 0));
        settle();
        const int firstCube = cube(*first);
        const int secondCube = cube(*second);
        const auto both = [this] {
            mPositions[0].x() += 10.f;
            mPositions[1].x() += 10.f;
            advance();
        };
        both();
        ASSERT_TRUE(fine(firstCube));
        // The second outranks the first; both keep moving.
        setBrightness(*second, 2500.f);
        both();
        EXPECT_EQ(coarseFaces(secondCube), 6);
        EXPECT_FALSE(fine(secondCube));
        EXPECT_GT(record(firstCube).mWeight, 0.f);
        // The slot passes on once the first has faded.
        for (int frame = 0; frame < 4; ++frame)
            both();
        EXPECT_FLOAT_EQ(record(firstCube).mWeight, 0.f);
        EXPECT_EQ(fineFaces(), 6);
        EXPECT_TRUE(fine(secondCube));
        EXPECT_FALSE(fine(firstCube));
    }

    TEST_F(WorldShadowsTest, FadesTheSecondMovingLightOut)
    {
        addLight(2.f, osg::Vec3f(0, 0, 0));
        addLight(1.f, osg::Vec3f(600, 0, 0));
        settle();
        ASSERT_EQ(mShadows.getMapped(), 2);
        ASSERT_FLOAT_EQ(record(1).mWeight, 1.f);
        for (int step = 0; step < 3; ++step)
        {
            mPositions[0].x() += 10.f;
            mPositions[1].x() += 10.f;
            advance();
            // Only the brighter light is redrawn.
            EXPECT_EQ(mShadows.getQueued(), 6u);
            EXPECT_FLOAT_EQ(record(0).mWeight, 1.f);
        }
        EXPECT_LT(record(1).mWeight, 0.5f);
    }

    TEST_F(WorldShadowsTest, KeepsTheDrawnOriginWhileFading)
    {
        addLight(2.f, osg::Vec3f(0, 0, 0));
        addLight(1.f, osg::Vec3f(600, 0, 0));
        settle();
        ASSERT_FLOAT_EQ(record(1).mWeight, 1.f);
        for (int step = 0; step < 2; ++step)
        {
            mPositions[0].x() += 10.f;
            mPositions[1].x() += 10.f;
            advance();
            ASSERT_GT(record(1).mWeight, 0.f);
            // Its layers still hold the draw from 600.
            EXPECT_FLOAT_EQ(record(1).mOrigin.x(), 600.f);
            EXPECT_EQ(record(1).mOpen, 0u);
        }
    }

    TEST_F(WorldShadowsTest, KeepsPendingCubeWhole)
    {
        addLight(2.f, osg::Vec3f(0, 0, 0));
        addLight(1.f, osg::Vec3f(600, 0, 0));
        settle();
        ASSERT_FLOAT_EQ(record(1).mWeight, 1.f);
        mPositions[0].x() += 10.f;
        mPositions[1].x() += 10.f;
        advance();
        ASSERT_FLOAT_EQ(record(1).mOrigin.x(), 600.f);
        ASSERT_EQ(record(1).mOpen, 0u);
        ASSERT_GT(record(1).mWeight, 0.f);
        mPositions[0].x() += 10.f;
        advance();
        EXPECT_EQ(mShadows.getQueued(), 6u);
        EXPECT_FLOAT_EQ(record(1).mOrigin.x(), 600.f);
        EXPECT_EQ(record(1).mOpen, 0u);
        EXPECT_GT(record(1).mWeight, 0.f);
    }

    TEST_F(WorldShadowsTest, StepsASlowLight)
    {
        mShadows.prepare(true, osg::Vec3f(0, -200, 0));
        addLight(1.f, osg::Vec3f(0, 0, 0));
        settle();
        ASSERT_EQ(mShadows.getQueued(), 0u);
        // A quarter unit a frame stays under the move threshold.
        for (int step = 0; step < 3; ++step)
        {
            SCOPED_TRACE(step);
            mPositions[0].x() += 0.25f;
            advance();
            EXPECT_EQ(mShadows.getQueued(), 6u);
            EXPECT_FLOAT_EQ(record(0).mOrigin.x(), mPositions[0].x());
            EXPECT_EQ(record(0).mOpen, 0u);
            EXPECT_FLOAT_EQ(record(0).mWeight, 1.f);
        }
        advance();
        EXPECT_EQ(mShadows.getQueued(), 0u);
    }

    TEST_F(WorldShadowsTest, StepsSlowLightsFine)
    {
        mShadows.configure({ .mEnabled = true, .mLights = 2, .mFine = 1 });
        mShadows.prepare(true, osg::Vec3f(0, -200, 0));
        addLight(1.f, osg::Vec3f(0, 0, 0));
        settle();
        ASSERT_FALSE(fine(0));
        mPositions[0].x() += 0.25f;
        advance();
        // A free fine slot takes the slow light whole.
        EXPECT_EQ(fineFaces(), 6);
        EXPECT_TRUE(fine(0));
        EXPECT_EQ(record(0).mLayer, WorldShadowManager::sFineLayer);
        EXPECT_FLOAT_EQ(record(0).mOrigin.x(), 0.25f);
        EXPECT_FLOAT_EQ(record(0).mWeight, 1.f);
    }

    TEST_F(WorldShadowsTest, StepsSlowLightsAfterMovers)
    {
        mShadows.prepare(true, osg::Vec3f(0, -200, 0));
        addLight(2.f, osg::Vec3f(0, 0, 0));
        addLight(1.f, osg::Vec3f(200, 0, 0));
        settle();
        mPositions[0].x() += 10.f;
        mPositions[1].x() += 0.5f;
        advance();
        // The mover keeps six views; the step takes two.
        EXPECT_EQ(coarseFaces(0), 6);
        EXPECT_EQ(mShadows.getQueued(), 8u);
        EXPECT_EQ(mShadows.getMoved(), 0);
        EXPECT_FLOAT_EQ(record(1).mOrigin.x(), 200.f);
        EXPECT_EQ(record(1).mOpen, 0u);
        EXPECT_FLOAT_EQ(record(1).mWeight, 1.f);
        advance();
        EXPECT_EQ(mShadows.getQueued(), 6u);
        EXPECT_FLOAT_EQ(record(1).mOrigin.x(), 200.5f);
        EXPECT_FLOAT_EQ(record(1).mWeight, 1.f);
    }

    TEST_F(WorldShadowsTest, StepsIntoTheLowestFreeSet)
    {
        mShadows.configure({ .mEnabled = true, .mLights = 2, .mGrowth = 1 });
        mShadows.prepare(true, osg::Vec3f(0, -200, 0));
        addLight(2.f, osg::Vec3f(0, 0, 0));
        addLight(1.f, osg::Vec3f(200, 0, 0));
        settle();
        EXPECT_EQ(mShadows.getLayers(), 12);
        EXPECT_EQ(mShadows.getLayerCap(), 30);
        mPositions[0].x() += 10.f;
        mPositions[1].x() += 0.5f;
        advance();
        // The step draws past the cubes, not at the cap.
        ASSERT_EQ(mFaces.size(), 8u);
        EXPECT_EQ(
            std::count_if(mFaces.begin(), mFaces.end(), [](const DrawnFace& face) { return face.mLayer / 6 == 2; }), 2);
        EXPECT_EQ(mShadows.getLayers(), 18);
        settle();
        EXPECT_FLOAT_EQ(record(1).mOrigin.x(), 200.5f);
        EXPECT_LT(record(1).mLayer, 18u);
        EXPECT_EQ(mShadows.getLayers(), 18);
    }

    TEST_F(WorldShadowsTest, GrowsTheAtlasWithItsCubes)
    {
        mShadows.configure({ .mEnabled = true, .mLights = 8, .mGrowth = 2 });
        // One step stands before any light.
        EXPECT_EQ(mShadows.getLayers(), 12);
        EXPECT_EQ(mShadows.getLayerCap(), 66);
        for (int light = 0; light < 3; ++light)
            addLight(1.f, osg::Vec3f(100.f * static_cast<float>(light), 0, 0));
        settle();
        EXPECT_EQ(mShadows.getLayers(), 24);
        std::array<std::uint32_t, 3> layers{};
        for (std::size_t index = 0; index < layers.size(); ++index)
            layers[index] = record(static_cast<std::size_t>(cube(*mSources[index]))).mLayer;
        for (int light = 3; light < 5; ++light)
            addLight(1.f, osg::Vec3f(100.f * static_cast<float>(light), 0, 0));
        settle();
        EXPECT_EQ(mShadows.getLayers(), 36);
        // Live cubes keep their layers while the atlas grows.
        for (std::size_t index = 0; index < layers.size(); ++index)
            EXPECT_EQ(record(static_cast<std::size_t>(cube(*mSources[index]))).mLayer, layers[index]);
        for (const osg::ref_ptr<LightSource>& source : mSources)
        {
            ASSERT_GE(cube(*source), 0);
            EXPECT_LT(record(static_cast<std::size_t>(cube(*source))).mLayer, 36u);
        }
        // A cell change keeps the atlas for the next fill.
        mShadows.clearCubes();
        EXPECT_EQ(mShadows.getLayers(), 36);
    }

    TEST_F(WorldShadowsTest, ReusesTheLowestFreeSet)
    {
        mShadows.configure({ .mEnabled = true, .mLights = 4, .mGrowth = 1 });
        for (int light = 0; light < 3; ++light)
            addLight(1.f, osg::Vec3f(100.f * static_cast<float>(light), 0, 0));
        settle();
        const std::uint32_t middle = record(static_cast<std::size_t>(cube(*mSources[1]))).mLayer;
        // The middle light goes; its cube fades and frees.
        mSources.erase(mSources.begin() + 1);
        mPositions.erase(mPositions.begin() + 1);
        settle(40);
        ASSERT_EQ(mShadows.getMapped(), 2);
        addLight(1.f, osg::Vec3f(300, 0, 0));
        settle();
        EXPECT_EQ(record(static_cast<std::size_t>(cube(*mSources.back()))).mLayer, middle);
        EXPECT_EQ(mShadows.getLayers(), 18);
    }

    TEST_F(WorldShadowsTest, StepsSlowLightsInTurn)
    {
        mShadows.prepare(true, osg::Vec3f(0, -200, 0));
        addLight(1.f, osg::Vec3f(-100, 0, 0));
        addLight(1.f, osg::Vec3f(100, 0, 0));
        settle();
        std::array<int, 2> stepped{};
        for (int step = 0; step < 4; ++step)
        {
            SCOPED_TRACE(step);
            mPositions[0].x() += 0.25f;
            mPositions[1].x() += 0.25f;
            advance();
            // One cube a frame, never more.
            ASSERT_EQ(mFaces.size(), 6u);
            ++stepped.at(mFaces.front().mLayer / static_cast<int>(WorldShadowManager::sFaces));
            EXPECT_FLOAT_EQ(record(0).mWeight, 1.f);
            EXPECT_FLOAT_EQ(record(1).mWeight, 1.f);
        }
        EXPECT_EQ(stepped[0], 2);
        EXPECT_EQ(stepped[1], 2);
    }

    TEST_F(WorldShadowsTest, StepsASlowLightWhileALightMoves)
    {
        mStep = 1.0 / 120.0;
        mShadows.prepare(true, osg::Vec3f(0, -200, 0));
        const LightSource* carried = addLight(2.f, osg::Vec3f(0, 0, 0));
        const LightSource* lantern = addLight(1.f, osg::Vec3f(200, 0, 0));
        // Cubes fade in over thirty frames.
        settle(36);
        const int moving = cube(*carried);
        const int still = cube(*lantern);
        ASSERT_GE(moving, 0);
        ASSERT_GE(still, 0);
        const auto steps = [&](bool torch) {
            int count = 0;
            int faded = 0;
            int torn = 0;
            int overwritten = 0;
            for (int i = 0; i < 120; ++i)
            {
                const WorldShadowManager::Record before = record(still);
                // A carried torch moves every frame.
                if (torch)
                    mPositions[0].x() += i % 2 == 0 ? 10.f : -10.f;
                // A swinging lantern drifts a step every third frame.
                mPositions[1].x() += 0.1f;
                advance();
                if (torch)
                {
                    EXPECT_EQ(mShadows.getMoved(), moving) << i;
                    EXPECT_EQ(coarseFaces(moving), 6) << i;
                }
                const WorldShadowManager::Record& now = record(still);
                const bool stepped = now.mOrigin != before.mOrigin;
                count += stepped;
                faded += now.mWeight < 1.f;
                // Receivers read one whole cube from one origin.
                torn += now.mOpen != 0u;
                for (const DrawnFace& face : mFaces)
                {
                    const auto layer = static_cast<std::uint32_t>(face.mLayer);
                    const bool shown = layer >= now.mLayer && layer < now.mLayer + WorldShadowManager::sFaces;
                    overwritten += shown && !stepped;
                }
            }
            EXPECT_EQ(faded, 0) << torch;
            EXPECT_EQ(torn, 0) << torch;
            EXPECT_EQ(overwritten, 0) << torch;
            return count;
        };
        const int alone = steps(false);
        EXPECT_GE(alone, 39);
        // The lantern keeps its rate beside the torch.
        EXPECT_NEAR(steps(true), alone, 1);
    }

    TEST_F(WorldShadowsTest, StepsASlowLightFineWhileALightMoves)
    {
        mShadows.configure({ .mEnabled = true, .mLights = 2, .mFine = 3 });
        mStep = 1.0 / 120.0;
        mShadows.prepare(true, osg::Vec3f(0, -200, 0));
        addLight(2.f, osg::Vec3f(0, 0, 0));
        const LightSource* lantern = addLight(1.f, osg::Vec3f(200, 0, 0));
        settle(36);
        const int still = cube(*lantern);
        ASSERT_GE(still, 0);
        int steps = 0;
        for (int i = 0; i < 60; ++i)
        {
            mPositions[0].x() += i % 2 == 0 ? 10.f : -10.f;
            mPositions[1].x() += 0.1f;
            const osg::Vec3f before = record(still).mOrigin;
            advance();
            // The torch's six fine faces, then the step's.
            EXPECT_GE(fineFaces(), 6) << i;
            steps += record(still).mOrigin != before;
            EXPECT_EQ(record(still).mOpen, 0u) << i;
            EXPECT_FLOAT_EQ(record(still).mWeight, 1.f) << i;
        }
        EXPECT_GE(steps, 19);
        // A free fine slot takes each step.
        EXPECT_TRUE(fine(static_cast<std::size_t>(still)));
        EXPECT_NE(record(still).mLayer & WorldShadowManager::sFineLayer, 0u);
    }

    TEST_F(WorldShadowsTest, StepsASwingingLampByItsShadow)
    {
        mStep = 1.0 / 60.0;
        mShadows.prepare(true, osg::Vec3f(0, -400, 0));
        // An occluder 20 units under the lamp, the floor 300.
        mCasters
            = { osg::BoundingSphere(osg::Vec3f(0, 0, -22), 2.f), osg::BoundingSphere(osg::Vec3f(0, 0, -310), 10.f) };
        const LightSource* lamp = addLight(1.f, osg::Vec3f(0, 0, 0), 320.f);
        settle(36);
        const int index = cube(*lamp);
        ASSERT_GE(index, 0);
        // The occluder's edge cast onto the floor.
        const osg::Vec3f edge(2, 0, -22);
        const auto onFloor = [&](const osg::Vec3f& origin) {
            return origin + (edge - origin) * ((-300.f - origin.z()) / (edge.z() - origin.z()));
        };
        const float texel = 2.f * sTangent * 300.f / 256.f;
        osg::Vec3f shown = onFloor(record(index).mOrigin);
        float jump = 0.f;
        int steps = 0;
        // Six units each way over six seconds.
        for (int i = 1; i <= 360; ++i)
        {
            mPositions[0].x() = 6.f * std::sin(static_cast<float>(i) * osg::PIf / 180.f);
            advance();
            const osg::Vec3f now = onFloor(record(index).mOrigin);
            jump = std::max(jump, (now - shown).length());
            steps += now != shown;
            shown = now;
            EXPECT_FLOAT_EQ(record(index).mWeight, 1.f) << i;
        }
        EXPECT_LT(jump, texel) << steps << " steps";
    }

    TEST_F(WorldShadowsTest, StepsALampWithoutNearCastersByView)
    {
        mStep = 1.0 / 60.0;
        const osg::Vec3f eye(0, -400, 0);
        mShadows.prepare(true, eye);
        // A room holding the lamp, a pillar 150 units off.
        mCasters = { osg::BoundingSphere(osg::Vec3f(0, 0, 0), 4096.f), osg::BoundingSphere(osg::Vec3f(170, 0, 0), 20.f),
            osg::BoundingSphere(osg::Vec3f(0, 0, -310), 10.f) };
        const LightSource* lamp = addLight(1.f, osg::Vec3f(0, 0, 0), 320.f);
        settle(36);
        const int index = cube(*lamp);
        ASSERT_GE(index, 0);
        osg::Vec3f origin = record(index).mOrigin;
        int steps = 0;
        int expected = 0;
        for (int i = 1; i <= 360; ++i)
        {
            mPositions[0].x() = 6.f * std::sin(static_cast<float>(i) * osg::PIf / 180.f);
            const osg::Vec3f before = record(index).mOrigin;
            advance();
            steps += record(index).mOrigin != before;
            // A 1024th of the eye distance, as without casters.
            if ((mPositions[0] - origin).length() > (mPositions[0] - eye).length() / 1024.f)
            {
                origin = mPositions[0];
                ++expected;
            }
        }
        EXPECT_EQ(steps, expected);
    }

    TEST_F(WorldShadowsTest, StepsAHousedLampAtTheNearPlane)
    {
        mShadows.prepare(true, osg::Vec3f(0, -400, 0));
        const LightSource* lamp = addLight(1.f, osg::Vec3f(0, 0, 0), 320.f);
        settle();
        setMovingRate(30);
        // A lantern's swinging cage holds the light.
        mParted.emplace_back(osg::BoundingSphere(osg::Vec3f(0, 0, -5), 20.f),
            SceneUtil::WorldPart{
                osg::Vec3f(0, 0, -5), { osg::Vec3f(8, 0, 0), osg::Vec3f(0, 8, 0), osg::Vec3f(0, 0, 12) } });
        settle();
        const int index = cube(*lamp);
        ASSERT_GE(index, 0);
        int steps = 0;
        for (int i = 0; i < 12; ++i)
        {
            mPositions[0].x() += 0.03f;
            const osg::Vec3f before = record(index).mOrigin;
            advance();
            steps += record(index).mOrigin != before;
            EXPECT_FLOAT_EQ(record(index).mWeight, 1.f) << i;
        }
        // Its cage throws each step onto far receivers.
        EXPECT_EQ(steps, 12);
    }

    TEST_F(WorldShadowsTest, ReadsAClosedUndrawnFaceAsLit)
    {
        mCasters.clear();
        mCasters.emplace_back(osg::Vec3f(0, 0, 100), 10.f);
        addLight(1.f, osg::Vec3f(0, 0, 0));
        settle();
        ASSERT_FLOAT_EQ(record(0).mWeight, 1.f);
        ASSERT_EQ(record(0).mOpen, ~(1u << 4) & 0x3fu);

        // Three open faces gain casters; two fit the budget.
        for (const osg::Vec3f& centre : { osg::Vec3f(100, 0, 0), osg::Vec3f(-100, 0, 0), osg::Vec3f(0, 100, 0) })
        {
            mCasters.emplace_back(centre, 10.f);
            mChanges.emplace_back(centre, 10.f);
        }
        ++mRevision;
        advance();
        ASSERT_EQ(mShadows.getQueued(), 2u);
        const unsigned int closed = ~record(0).mOpen & 0x3fu;
        // Face 4 and the two drawn this frame.
        EXPECT_EQ(std::popcount(closed), 3);
        advance();
        EXPECT_EQ(std::popcount(~record(0).mOpen & 0x3fu), 4);
    }

    TEST_F(WorldShadowsTest, CostsNothingWhileOff)
    {
        mShadows.configure({ .mEnabled = false, .mLights = 8 });
        mShadows.prepare(true, osg::Vec3f());
        addLight(1.f, osg::Vec3f(0, 0, 0));
        settle();
        EXPECT_FALSE(mShadows.getMode());
        EXPECT_EQ(mShadows.getMapped(), 0);
        EXPECT_EQ(mShadows.getQueued(), 0u);
    }

    TEST_F(WorldShadowsTest, RedrawsMovingCastersAtTheRate)
    {
        // 120 frames a second.
        mStep = 1.0 / 120.0;
        addLight(1.f, osg::Vec3f(0, 0, 0));
        settle();
        // A banner beside the light on face +x.
        mMovers.emplace_back(osg::Vec3f(100, 0, 0), 10.f);
        for (const int rate : { 30, 60, 15 })
        {
            setMovingRate(rate);
            settle(24);
            EXPECT_NEAR(overlays(0, 120), rate, 1) << rate;
        }
        // Above the frame rate, every frame.
        mStep = 1.0 / 20.0;
        setMovingRate(60);
        settle(4);
        EXPECT_EQ(overlays(0, 20), 20);
    }

    TEST_F(WorldShadowsTest, LeavesMovingCastersOutAtZero)
    {
        mStep = 1.0 / 120.0;
        addLight(1.f, osg::Vec3f(0, 0, 0));
        settle();
        mMovers.emplace_back(osg::Vec3f(100, 0, 0), 10.f);
        setMovingRate(0);
        for (int i = 0; i < 120; ++i)
        {
            advance();
            EXPECT_TRUE(mFaces.empty());
        }
        EXPECT_EQ(mShadows.getCacheLayers(), 0);
        EXPECT_EQ(record(0).mOpen, 0u);
    }

    TEST_F(WorldShadowsTest, LeavesMovingCastersOutWithoutACache)
    {
        mStep = 1.0 / 120.0;
        addLight(1.f, osg::Vec3f(0, 0, 0));
        settle();
        mMovers.emplace_back(osg::Vec3f(100, 0, 0), 10.f);
        // A non-discrete device sizes no cache.
        setMovingRate(30, 0);
        for (int i = 0; i < 120; ++i)
        {
            advance();
            EXPECT_TRUE(mFaces.empty());
        }
        EXPECT_EQ(mShadows.getCacheLayers(), 0);
    }

    TEST_F(WorldShadowsTest, KeepsTheCacheWithinTheDeviceCap)
    {
        mStep = 1.0 / 120.0;
        addLight(1.f, osg::Vec3f(0, 0, 0));
        settle();
        // A mover around the light meets every face.
        mMovers.emplace_back(osg::Vec3f(0, 0, 0), 50.f);
        setMovingRate(30, 4);
        settle(24);
        EXPECT_EQ(mShadows.getCacheLayers(), 4);
    }

    TEST_F(WorldShadowsTest, ReusesTheStaticCache)
    {
        mStep = 1.0 / 120.0;
        addLight(1.f, osg::Vec3f(0, 0, 0));
        settle();
        setMovingRate(30);
        mMovers.emplace_back(osg::Vec3f(100, 0, 0), 10.f);
        // The first redraw bakes the static depth, then overlays it.
        advance();
        ASSERT_EQ(mFaces.size(), 2u);
        EXPECT_EQ(mFaces[0].mLayer, 0);
        EXPECT_EQ(mFaces[0].mContent, SceneUtil::FaceContent::Static);
        EXPECT_EQ(mFaces[0].mCacheOp, SceneUtil::FaceCache::Store);
        EXPECT_EQ(mFaces[1].mLayer, 0);
        EXPECT_EQ(mFaces[1].mContent, SceneUtil::FaceContent::Movers);
        EXPECT_EQ(mFaces[1].mCacheOp, SceneUtil::FaceCache::Load);
        const int cache = mFaces[0].mCache;
        EXPECT_GE(cache, 0);
        EXPECT_EQ(mFaces[1].mCache, cache);
        EXPECT_GE(mShadows.getCacheLayers(), 1);
        // Later redraws load the same depth, without a static draw.
        for (int i = 0; i < 120; ++i)
        {
            advance();
            for (const DrawnFace& face : mFaces)
            {
                EXPECT_EQ(face.mContent, SceneUtil::FaceContent::Movers);
                EXPECT_EQ(face.mCacheOp, SceneUtil::FaceCache::Load);
                EXPECT_EQ(face.mCache, cache);
            }
        }
        // A static change bakes again at the next redraw.
        ++mRevision;
        mChanges.emplace_back(osg::Vec3f(100, 0, 0), 10.f);
        int bakes = 0;
        for (int i = 0; i < 6; ++i)
        {
            advance();
            bakes += static_cast<int>(std::count_if(mFaces.begin(), mFaces.end(), [&](const DrawnFace& face) {
                return face.mCacheOp == SceneUtil::FaceCache::Store && face.mCache == cache;
            }));
        }
        EXPECT_EQ(bakes, 1);
        // The face reads its draw while it holds movers.
        EXPECT_EQ(record(0).mOpen & 1u, 0u);
    }

    TEST_F(WorldShadowsTest, ClearsAMovedCasterInTheSameFrame)
    {
        mStep = 1.0 / 120.0;
        addLight(1.f, osg::Vec3f(0, 0, 0));
        settle();
        setMovingRate(30);
        mMovers.emplace_back(osg::Vec3f(100, 0, 0), 10.f);
        settle(12);
        // A script moves it from face +x to face +z.
        mMovers[0] = osg::BoundingSphere(osg::Vec3f(0, 0, 100), 10.f);
        advance();
        // Both faces redraw in one frame: no gap, no double.
        EXPECT_EQ(drawn(0, SceneUtil::FaceContent::Movers), 1);
        EXPECT_EQ(drawn(4, SceneUtil::FaceContent::Static), 1);
        EXPECT_EQ(drawn(4, SceneUtil::FaceContent::Movers), 1);
        // Once clear, face +x draws nothing more.
        for (int i = 0; i < 120; ++i)
        {
            advance();
            EXPECT_EQ(drawn(0, SceneUtil::FaceContent::Movers), 0);
            EXPECT_EQ(drawn(0, SceneUtil::FaceContent::Static), 0);
        }
    }

    TEST_F(WorldShadowsTest, HoldsTheRateOnManyMoverFaces)
    {
        mStep = 1.0 / 120.0;
        addLight(1.f, osg::Vec3f(0, 0, 0));
        addLight(1.f, osg::Vec3f(1000, 0, 0));
        settle();
        setMovingRate(30);
        // A mover around each light meets all twelve faces.
        mMovers.emplace_back(osg::Vec3f(0, 0, 0), 50.f);
        mMovers.emplace_back(osg::Vec3f(1000, 0, 0), 50.f);
        settle(24);
        std::array<int, std::size_t{ 2 } * WorldShadowManager::sFaces> counts{};
        std::size_t most = 0;
        for (int i = 0; i < 120; ++i)
        {
            advance();
            most = std::max(most, mFaces.size());
            for (const DrawnFace& face : mFaces)
                if (face.mContent == SceneUtil::FaceContent::Movers)
                    ++counts[static_cast<std::size_t>(face.mLayer)];
        }
        // Every face keeps the rate.
        for (std::size_t layer = 0; layer < counts.size(); ++layer)
            EXPECT_NEAR(counts[layer], 30, 1) << layer;
        // Three views a frame on average, spread evenly.
        EXPECT_LE(most, 4u);
    }

    TEST_F(WorldShadowsTest, SpreadsMoverFacesAfterAHitch)
    {
        mStep = 1.0 / 120.0;
        addLight(1.f, osg::Vec3f(0, 0, 0));
        addLight(1.f, osg::Vec3f(1000, 0, 0));
        settle();
        setMovingRate(30);
        mMovers.emplace_back(osg::Vec3f(0, 0, 0), 50.f);
        mMovers.emplace_back(osg::Vec3f(1000, 0, 0), 50.f);
        settle(24);
        // One long frame leaves every face a period late.
        mFrame += 12;
        advance();
        std::array<int, std::size_t{ 2 } * WorldShadowManager::sFaces> counts{};
        std::size_t most = 0;
        for (int i = 0; i < 120; ++i)
        {
            advance();
            most = std::max(most, mFaces.size());
            for (const DrawnFace& face : mFaces)
                if (face.mContent == SceneUtil::FaceContent::Movers)
                    ++counts[static_cast<std::size_t>(face.mLayer)];
        }
        // The late faces spread out instead of drawing together.
        EXPECT_LE(most, 4u);
        for (std::size_t layer = 0; layer < counts.size(); ++layer)
            EXPECT_NEAR(counts[layer], 30, 1) << layer;
    }

    TEST_F(WorldShadowsTest, KeepsTheRateWhileALightMoves)
    {
        mStep = 1.0 / 120.0;
        const LightSource* carried = addLight(2.f, osg::Vec3f(0, 0, 0));
        const LightSource* lamp = addLight(1.f, osg::Vec3f(0, 1000, 0));
        settle();
        setMovingRate(30);
        // A banner beside the lamp on face +x.
        mMovers.emplace_back(osg::Vec3f(100, 1000, 0), 10.f);
        settle(24);
        const int moving = cube(*carried);
        const int still = cube(*lamp);
        ASSERT_GE(moving, 0);
        ASSERT_GE(still, 0);
        int count = 0;
        for (int i = 0; i < 120; ++i)
        {
            // A carried torch moves every frame.
            mPositions[0].x() -= 10.f;
            advance();
            ASSERT_EQ(mShadows.getMoved(), moving);
            EXPECT_EQ(coarseFaces(moving), 6) << i;
            count += drawn(still * static_cast<int>(WorldShadowManager::sFaces), SceneUtil::FaceContent::Movers);
        }
        // The banner keeps its rate beside the torch.
        EXPECT_NEAR(count, 30, 1);
    }

    TEST_F(WorldShadowsTest, RedrawsNearMoverFacesFirst)
    {
        mStep = 1.0 / 120.0;
        mShadows.prepare(true, osg::Vec3f(0, -200, 0));
        const LightSource* far = addLight(1.f, osg::Vec3f(2000, 0, 0));
        const LightSource* near = addLight(1.f, osg::Vec3f(0, 0, 0));
        settle();
        setMovingRate(30);
        // A mover around each light meets all its faces.
        mMovers.emplace_back(osg::Vec3f(2000, 0, 0), 50.f);
        mMovers.emplace_back(osg::Vec3f(0, 0, 0), 50.f);
        settle(24);
        const int nearCube = cube(*near);
        ASSERT_GE(nearCube, 0);
        ASSERT_GE(cube(*far), 0);
        // One long frame leaves twelve faces due for six views.
        mFrame += 12;
        advance();
        ASSERT_EQ(mFaces.size(), 6u);
        for (const DrawnFace& face : mFaces)
            EXPECT_EQ(face.mLayer / static_cast<int>(WorldShadowManager::sFaces), nearCube) << face.mLayer;
    }

    TEST_F(WorldShadowsTest, HoldsAMoverStillForItsOwnLight)
    {
        mStep = 1.0 / 120.0;
        const LightSource* brazier = addLight(1.f, osg::Vec3f(0, 0, 0));
        const LightSource* lamp = addLight(1.f, osg::Vec3f(250, 0, 0));
        settle();
        setMovingRate(30);
        // A brazier's turning orb holds the first light.
        mParted.emplace_back(osg::BoundingSphere(osg::Vec3f(0, 0, -20), 60.f),
            SceneUtil::WorldPart{
                osg::Vec3f(0, 0, -20), { osg::Vec3f(30, 0, 0), osg::Vec3f(0, 30, 0), osg::Vec3f(0, 0, 40) } });
        settle(24);
        const int own = cube(*brazier);
        const int other = cube(*lamp);
        ASSERT_GE(own, 0);
        ASSERT_GE(other, 0);
        std::array<int, 2> overlays{};
        for (int i = 0; i < 120; ++i)
        {
            advance();
            for (const DrawnFace& face : mFaces)
                if (face.mContent == SceneUtil::FaceContent::Movers)
                {
                    const int index = face.mLayer / static_cast<int>(WorldShadowManager::sFaces);
                    overlays[0] += index == own;
                    overlays[1] += index == other;
                }
        }
        // Its own light never redraws for the orb.
        EXPECT_EQ(overlays[0], 0);
        // The lamp beside it still sees the orb move.
        EXPECT_NEAR(overlays[1], 30, 1);
    }

    TEST_F(WorldShadowsTest, RedrawsTheBakeWhenAMoverStartsHoldingItsLight)
    {
        mStep = 1.0 / 120.0;
        const LightSource* lamp = addLight(1.f, osg::Vec3f(0, 0, 0));
        settle();
        setMovingRate(30);
        // A wheel below the lamp; its box misses the lamp.
        mParted.emplace_back(osg::BoundingSphere(osg::Vec3f(0, 0, -80), 40.f),
            SceneUtil::WorldPart{
                osg::Vec3f(0, 0, -80), { osg::Vec3f(30, 0, 0), osg::Vec3f(0, 30, 0), osg::Vec3f(0, 0, 30) } });
        settle(24);
        ASSERT_EQ(cube(*lamp), 0);
        constexpr int below = 5;
        EXPECT_NEAR(overlays(below, 120), 30, 1);
        // A turn sweeps a box corner over the lamp.
        mParted[0].second.mCenter = osg::Vec3f(0, 0, -25);
        advance();
        // Its bake lacks the wheel, so the face draws whole.
        EXPECT_EQ(drawn(below, SceneUtil::FaceContent::Movers), 0);
        EXPECT_EQ(drawn(below, SceneUtil::FaceContent::Static), 1);
        for (const DrawnFace& face : mFaces)
            EXPECT_NE(face.mCacheOp, SceneUtil::FaceCache::Load) << face.mLayer;
    }

    TEST_F(WorldShadowsTest, BakesAgainWhenAMoverStopsHoldingItsLight)
    {
        mStep = 1.0 / 120.0;
        const LightSource* lamp = addLight(1.f, osg::Vec3f(0, 0, 0));
        settle();
        setMovingRate(30);
        // A wheel holds the lamp; a chain below keeps moving.
        mParted.emplace_back(osg::BoundingSphere(osg::Vec3f(0, 0, -80), 40.f),
            SceneUtil::WorldPart{
                osg::Vec3f(0, 0, -25), { osg::Vec3f(30, 0, 0), osg::Vec3f(0, 30, 0), osg::Vec3f(0, 0, 30) } });
        mMovers.emplace_back(osg::Vec3f(0, 0, -150), 20.f);
        settle(24);
        ASSERT_EQ(cube(*lamp), 0);
        constexpr int below = 5;
        // The chain's bake holds the wheel; then it turns away.
        mParted[0].second.mCenter = osg::Vec3f(0, 0, -80);
        int bakes = 0;
        for (int i = 0; i < 5; ++i)
        {
            advance();
            bakes += static_cast<int>(std::count_if(mFaces.begin(), mFaces.end(), [&](const DrawnFace& face) {
                return face.mLayer == below && face.mCacheOp == SceneUtil::FaceCache::Store;
            }));
        }
        // A bake without the wheel replaces the held one.
        EXPECT_EQ(bakes, 1);
    }

    TEST(WorldShadowHousing, HoldsOnlyLightsInsideAPart)
    {
        // A box turned 45 degrees about z.
        const float side = 20.f * std::sqrt(0.5f);
        const SceneUtil::WorldPart turned{ osg::Vec3f(0, 0, 0),
            { osg::Vec3f(side, side, 0), osg::Vec3f(-side, side, 0), osg::Vec3f(0, 0, 20) } };
        EXPECT_TRUE(SceneUtil::worldHousing(std::span(&turned, 1), osg::Vec3f(10, 0, 5), 256.f));
        // Inside its world box, outside the box itself.
        EXPECT_FALSE(SceneUtil::worldHousing(std::span(&turned, 1), osg::Vec3f(17, 17, 0), 256.f));
        // A banner holds no lamp beside it.
        const SceneUtil::WorldPart banner{ osg::Vec3f(0, 0, 0),
            { osg::Vec3f(50, 0, 0), osg::Vec3f(0, 0, 0), osg::Vec3f(0, 0, 100) } };
        EXPECT_FALSE(SceneUtil::worldHousing(std::span(&banner, 1), osg::Vec3f(10, 0, 10), 256.f));
        // A ring around a building holds none of its candles.
        const SceneUtil::WorldPart ring{ osg::Vec3f(0, 0, 0),
            { osg::Vec3f(400, 0, 0), osg::Vec3f(0, 400, 0), osg::Vec3f(0, 0, 40) } };
        EXPECT_FALSE(SceneUtil::worldHousing(std::span(&ring, 1), osg::Vec3f(100, 0, 0), 224.f));
        EXPECT_TRUE(SceneUtil::worldHousing(std::span(&ring, 1), osg::Vec3f(100, 0, 0), 1600.f));
    }
}
