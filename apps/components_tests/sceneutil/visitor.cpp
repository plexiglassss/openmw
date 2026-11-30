#include <components/sceneutil/visitor.hpp>

#include <osg/FrameStamp>
#include <osg/Geometry>
#include <osg/Group>
#include <osg/MatrixTransform>

#include <osgParticle/ConstantRateCounter>
#include <osgParticle/ModularEmitter>
#include <osgParticle/ParticleSystem>
#include <osgParticle/ParticleSystemUpdater>
#include <osgParticle/RadialShooter>

#include <algorithm>

#include <gtest/gtest.h>

#include "../allocations.hpp"

namespace
{
    struct SceneUtilFindParentalPathTest : public ::testing::Test
    {
        // Leaf under left and right; right under lost and top.
        osg::ref_ptr<osg::Group> mRoot = new osg::Group;
        osg::ref_ptr<osg::Group> mTop = new osg::Group;
        osg::ref_ptr<osg::Group> mLost = new osg::Group;
        osg::ref_ptr<osg::Group> mLeft = new osg::Group;
        osg::ref_ptr<osg::Group> mRight = new osg::Group;
        osg::ref_ptr<osg::Node> mLeaf = new osg::Node;

        SceneUtilFindParentalPathTest()
        {
            mRoot->addChild(mLeft.get());
            mRoot->addChild(mTop.get());
            mLost->addChild(mRight.get());
            mTop->addChild(mRight.get());
            mLeft->addChild(mLeaf.get());
            mRight->addChild(mLeaf.get());
        }
    };

    TEST_F(SceneUtilFindParentalPathTest, matchesFirstParentalPathFromRoot)
    {
        osg::NodePath path;
        ASSERT_TRUE(SceneUtil::findParentalPath(*mLeaf, nullptr, path));
        EXPECT_EQ(path, mLeaf->getParentalNodePaths().front());
        EXPECT_EQ(path, (osg::NodePath{ mRoot.get(), mLeft.get(), mLeaf.get() }));
    }

    TEST_F(SceneUtilFindParentalPathTest, matchesFirstParentalPathThroughTop)
    {
        const osg::NodePathList paths = mLeaf->getParentalNodePaths(mTop.get());
        const auto expected = std::find_if(paths.begin(), paths.end(),
            [&](const osg::NodePath& path) { return std::find(path.begin(), path.end(), mTop.get()) != path.end(); });
        ASSERT_NE(expected, paths.end());
        osg::NodePath path;
        ASSERT_TRUE(SceneUtil::findParentalPath(*mLeaf, mTop.get(), path));
        EXPECT_EQ(path, *expected);
        EXPECT_EQ(path, (osg::NodePath{ mTop.get(), mRight.get(), mLeaf.get() }));
    }

    TEST_F(SceneUtilFindParentalPathTest, failsWithoutPathThroughTop)
    {
        osg::NodePath path{ mRoot.get() };
        EXPECT_FALSE(SceneUtil::findParentalPath(*mLeft, mLost.get(), path));
        EXPECT_TRUE(path.empty());
    }

    TEST_F(SceneUtilFindParentalPathTest, reusedPathDoesNotAllocate)
    {
        osg::NodePath path;
        ASSERT_TRUE(SceneUtil::findParentalPath(*mLeaf, mTop.get(), path));
        const std::size_t before = TestingOpenMW::allocationCount();
        ASSERT_TRUE(SceneUtil::findParentalPath(*mLeaf, mTop.get(), path));
        ASSERT_TRUE(SceneUtil::findParentalPath(*mLeaf, nullptr, path));
        EXPECT_EQ(TestingOpenMW::allocationCount(), before);
    }

    constexpr osg::Node::NodeMask sParticleMask = 1u << 16;
    constexpr osg::Node::NodeMask sCasterMask = 1u << 10;

    struct SceneUtilMaskParticleBranchesTest : public ::testing::Test
    {
        // Root holds candles and flames; flames hold only particles.
        osg::ref_ptr<osg::Group> mRoot = new osg::Group;
        osg::ref_ptr<osg::Group> mCandles = new osg::Group;
        osg::ref_ptr<osg::Group> mFlames = new osg::Group;
        osg::ref_ptr<osg::Group> mChain = new osg::Group;
        osg::ref_ptr<osg::Group> mInner = new osg::Group;
        osg::ref_ptr<osg::Group> mEmpty = new osg::Group;
        osg::ref_ptr<osgParticle::ParticleSystem> mParticles = new osgParticle::ParticleSystem;
        osg::ref_ptr<osgParticle::ModularEmitter> mEmitter = new osgParticle::ModularEmitter;
        osg::ref_ptr<osgParticle::ParticleSystemUpdater> mUpdater = new osgParticle::ParticleSystemUpdater;

        SceneUtilMaskParticleBranchesTest()
        {
            mParticles->setFreezeOnCull(false);
            mParticles->setNodeMask(sParticleMask);
            mEmitter->setParticleSystem(mParticles);
            osg::ref_ptr<osgParticle::ConstantRateCounter> counter = new osgParticle::ConstantRateCounter;
            counter->setNumberOfParticlesPerSecondToCreate(1);
            mEmitter->setCounter(counter);
            osg::ref_ptr<osgParticle::RadialShooter> shooter = new osgParticle::RadialShooter;
            shooter->setInitialSpeedRange(0.f, 0.f);
            mEmitter->setShooter(shooter);
            mUpdater->addParticleSystem(mParticles);

            mRoot->addChild(mCandles);
            mCandles->addChild(new osg::Geometry);
            mRoot->addChild(mFlames);
            mFlames->addChild(mEmitter);
            mFlames->addChild(mChain);
            mChain->addChild(mInner);
            mInner->addChild(mUpdater);
            mInner->addChild(mParticles);
            mFlames->addChild(mEmpty);
        }
    };

    TEST_F(SceneUtilMaskParticleBranchesTest, masksHighestParticleOnlyBranch)
    {
        SceneUtil::maskParticleBranches(*mRoot, sParticleMask);
        EXPECT_EQ(mFlames->getNodeMask(), sParticleMask);
        EXPECT_EQ(mChain->getNodeMask(), ~0u);
        EXPECT_EQ(mInner->getNodeMask(), ~0u);
        EXPECT_EQ(mEmitter->getNodeMask(), ~0u);
        EXPECT_EQ(mEmpty->getNodeMask(), ~0u);
        EXPECT_EQ(mCandles->getNodeMask(), ~0u);
        EXPECT_EQ(mRoot->getNodeMask(), ~0u);
    }

    TEST_F(SceneUtilMaskParticleBranchesTest, keepsBranchWithCasterUnmasked)
    {
        mFlames->addChild(new osg::Geometry);
        SceneUtil::maskParticleBranches(*mRoot, sParticleMask);
        EXPECT_EQ(mFlames->getNodeMask(), ~0u);
        EXPECT_EQ(mEmitter->getNodeMask(), sParticleMask);
        EXPECT_EQ(mChain->getNodeMask(), sParticleMask);
        EXPECT_EQ(mInner->getNodeMask(), ~0u);
        EXPECT_EQ(mEmpty->getNodeMask(), ~0u);
        EXPECT_EQ(mCandles->getNodeMask(), ~0u);
    }

    TEST_F(SceneUtilMaskParticleBranchesTest, shadowPassSkipsWhatMainViewRuns)
    {
        SceneUtil::maskParticleBranches(*mRoot, sParticleMask);
        SceneUtil::FindByClassVisitor casters("Geometry");
        casters.setTraversalMask(sCasterMask);
        mRoot->accept(casters);
        EXPECT_EQ(casters.mFoundNodes.size(), 1u);

        osg::ref_ptr<osg::FrameStamp> stamp = new osg::FrameStamp;
        osg::NodeVisitor cull(osg::NodeVisitor::CULL_VISITOR, osg::NodeVisitor::TRAVERSE_ALL_CHILDREN);
        cull.setFrameStamp(stamp);
        const auto pass = [&](unsigned int frame, osg::Node::NodeMask mask) {
            stamp->setFrameNumber(frame);
            stamp->setSimulationTime(frame - 1);
            cull.setTraversalMask(mask);
            mRoot->accept(cull);
        };
        pass(1, ~0u);
        pass(2, ~0u);
        ASSERT_EQ(mParticles->numParticles(), 1);
        EXPECT_DOUBLE_EQ(mParticles->getParticle(0)->getAge(), 1.0);

        pass(3, sCasterMask);
        EXPECT_EQ(mParticles->numParticles(), 1);
        EXPECT_DOUBLE_EQ(mParticles->getParticle(0)->getAge(), 1.0);
        pass(3, ~0u);
        EXPECT_EQ(mParticles->numParticles(), 2);
        EXPECT_DOUBLE_EQ(mParticles->getParticle(0)->getAge(), 2.0);
    }

    constexpr osg::Node::NodeMask sEffectMask = 1u << 11;

    struct SceneUtilMarkActorPartsTest : public ::testing::Test
    {
        // Skin at root, fire on head, torch in hand.
        osg::ref_ptr<osg::Group> mRoot = new osg::Group;
        osg::ref_ptr<osg::MatrixTransform> mPelvis = new osg::MatrixTransform;
        osg::ref_ptr<osg::MatrixTransform> mNeck = new osg::MatrixTransform;
        osg::ref_ptr<osg::MatrixTransform> mHead = new osg::MatrixTransform;
        osg::ref_ptr<osg::MatrixTransform> mHand = new osg::MatrixTransform;
        osg::ref_ptr<osgParticle::ModularEmitter> mFire = new osgParticle::ModularEmitter;
        osg::ref_ptr<osg::Group> mTorch = new osg::Group;
        osg::ref_ptr<osg::Group> mFlame = new osg::Group;

        SceneUtilMarkActorPartsTest()
        {
            mRoot->addChild(new osg::Geometry);
            mRoot->addChild(mPelvis);
            mPelvis->addChild(mNeck);
            mNeck->addChild(mHead);
            mHead->addChild(mFire);
            mPelvis->addChild(mHand);
            mHand->addChild(mTorch);
            mTorch->addChild(new osg::Geometry);
            mTorch->addChild(mFlame);
            mFlame->addChild(new osgParticle::ModularEmitter);
            mFlame->addChild(new osgParticle::ParticleSystem);
        }

        std::size_t countCasters()
        {
            SceneUtil::FindByClassVisitor casters("Geometry");
            casters.setTraversalMask(sCasterMask);
            mRoot->accept(casters);
            return casters.mFoundNodes.size();
        }
    };

    TEST_F(SceneUtilMarkActorPartsTest, marksActorHierarchy)
    {
        SceneUtil::maskParticleBranches(*mRoot, sParticleMask);
        EXPECT_EQ(mNeck->getNodeMask(), sParticleMask);
        EXPECT_EQ(mFlame->getNodeMask(), sParticleMask);
        EXPECT_EQ(mHead->getNodeMask(), ~0u);
        EXPECT_EQ(mFire->getNodeMask(), ~0u);
        EXPECT_EQ(mPelvis->getNodeMask(), ~0u);
        EXPECT_EQ(mHand->getNodeMask(), ~0u);
        EXPECT_EQ(mTorch->getNodeMask(), ~0u);
        EXPECT_EQ(countCasters(), 2u);
    }

    TEST_F(SceneUtilMarkActorPartsTest, attachedCasterUnmasksItsPath)
    {
        SceneUtil::maskParticleBranches(*mRoot, sParticleMask);
        // A glowing helmet lands on the fiery head.
        osg::ref_ptr<osg::Group> helmet = new osg::Group;
        helmet->addChild(new osg::Geometry);
        osg::ref_ptr<osg::Group> glow = new osg::Group;
        glow->addChild(new osgParticle::ModularEmitter);
        helmet->addChild(glow);
        mHead->addChild(helmet);
        SceneUtil::markAttachedPart(*helmet, *mRoot, sParticleMask);
        EXPECT_EQ(mNeck->getNodeMask(), ~0u);
        EXPECT_EQ(mHead->getNodeMask(), ~0u);
        EXPECT_EQ(helmet->getNodeMask(), ~0u);
        EXPECT_EQ(glow->getNodeMask(), sParticleMask);
        EXPECT_EQ(countCasters(), 3u);

        SceneUtil::maskParticleBranches(*mRoot, sParticleMask);
        EXPECT_EQ(mNeck->getNodeMask(), ~0u);
        EXPECT_EQ(mHead->getNodeMask(), ~0u);
        EXPECT_EQ(mFire->getNodeMask(), sParticleMask);
        EXPECT_EQ(countCasters(), 3u);
    }

    TEST_F(SceneUtilMarkActorPartsTest, attachedEffectKeepsBranchMarked)
    {
        SceneUtil::maskParticleBranches(*mRoot, sParticleMask);
        osg::ref_ptr<osg::Group> effect = new osg::Group;
        effect->setNodeMask(sEffectMask);
        effect->addChild(new osg::Geometry);
        mHead->addChild(effect);
        SceneUtil::markAttachedPart(*effect, *mRoot, sParticleMask);
        osg::ref_ptr<osg::Group> sparks = new osg::Group;
        sparks->addChild(new osgParticle::ModularEmitter);
        mHead->addChild(sparks);
        SceneUtil::markAttachedPart(*sparks, *mRoot, sParticleMask);
        EXPECT_EQ(mNeck->getNodeMask(), sParticleMask);

        SceneUtil::maskParticleBranches(*mRoot, sParticleMask);
        EXPECT_EQ(mNeck->getNodeMask(), sParticleMask);
        EXPECT_EQ(effect->getNodeMask(), sEffectMask);
        EXPECT_EQ(countCasters(), 2u);
    }

    TEST_F(SceneUtilMarkActorPartsTest, heldLightUnmasksItsPath)
    {
        SceneUtil::maskParticleBranches(*mRoot, sParticleMask);
        // A light lands inside the marked flames.
        osg::ref_ptr<osg::Node> light = new osg::Node;
        light->setNodeMask(sEffectMask);
        mFlame->addChild(light);
        SceneUtil::unmaskParticlePath(*light, *mRoot, sParticleMask);
        EXPECT_EQ(mFlame->getNodeMask(), ~0u);
        EXPECT_EQ(mNeck->getNodeMask(), sParticleMask);

        SceneUtil::maskParticleBranches(*mRoot, sParticleMask);
        EXPECT_EQ(mFlame->getNodeMask(), ~0u);
        EXPECT_EQ(mFlame->getChild(0)->getNodeMask(), sParticleMask);
        EXPECT_EQ(mFlame->getChild(1)->getNodeMask(), sParticleMask);
    }
}
