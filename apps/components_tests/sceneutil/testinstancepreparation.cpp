#include <components/resource/sceneinstancecache.hpp>
#include <components/sceneutil/clone.hpp>
#include <components/sceneutil/morphgeometry.hpp>
#include <components/sceneutil/riggeometry.hpp>
#include <components/sceneutil/templateref.hpp>
#include <components/resource/boundedcache.hpp>

#include <osg/Group>
#include <osg/Texture2D>
#include <osg/ValueObject>
#include <osgParticle/ParticleSystem>
#include <osgParticle/ParticleSystemUpdater>

#include <components/nifosg/particle.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <thread>

namespace
{
    TEST(EffectTemplateRetention, NifParticlesAreAllowedOnlyForImmutableEffects)
    {
        osg::ref_ptr<NifOsg::ParticleSystem> particles = new NifOsg::ParticleSystem;
        particles->setQuota(4);
        osg::ref_ptr<osg::Group> source = new osg::Group;
        source->addChild(particles);
        const auto empty = SceneUtil::estimateRetainedEffectBytes(*source);
        ASSERT_TRUE(empty);
        ASSERT_NE(particles->createParticle(nullptr), nullptr);
        const auto populated = SceneUtil::estimateRetainedEffectBytes(*source);
        ASSERT_TRUE(populated);
        EXPECT_GE(*populated, *empty + sizeof(osgParticle::Particle));
        EXPECT_FALSE(SceneUtil::estimateInstanceBytes(*source));
        EXPECT_FALSE(SceneUtil::estimateRetainedSceneBytes(*source));
        particles->setEstimatedMaxNumOfParticles(65536);
        EXPECT_FALSE(SceneUtil::estimateRetainedEffectBytes(*source));
        particles->setEstimatedMaxNumOfParticles(0);
        ASSERT_TRUE(SceneUtil::estimateRetainedEffectBytes(*source));

        // A hidden source containing a foreign dynamic drawable rejects
        // the whole graph, even if all visible particles were supported.
        osg::ref_ptr<osg::Group> hidden = new osg::Group;
        hidden->setNodeMask(0);
        hidden->addChild(new osgParticle::ParticleSystem);
        SceneUtil::addTemplateRef(*source, hidden);
        EXPECT_FALSE(SceneUtil::estimateRetainedEffectBytes(*source));
    }

    TEST(EffectTemplateRetention, ExistingBudgetAndLifetimeStillApply)
    {
        constexpr std::size_t budget = 32 * 1024 * 1024;
        Resource::BoundedCache<int, osg::ref_ptr<const osg::Node>> cache(64, budget, 90);
        osg::ref_ptr<osg::Group> source = new osg::Group;
        source->addChild(new NifOsg::ParticleSystem);
        const auto small = SceneUtil::estimateRetainedEffectBytes(*source);
        ASSERT_TRUE(small);
        ASSERT_TRUE(cache.put(1, source, *small, cache.generation(), 0));
        EXPECT_EQ(cache.get(1, 40).get(), source.get());
        EXPECT_FALSE(cache.get(1, 131));
        for (unsigned unit = 0; unit < 8; ++unit)
            source->getOrCreateStateSet()->setTextureAttribute(unit, new osg::Texture2D);
        const auto large = SceneUtil::estimateRetainedEffectBytes(*source);
        ASSERT_TRUE(large);
        EXPECT_GT(*large, budget);
        EXPECT_FALSE(cache.put(2, source, *large, cache.generation(), 132));
    }

    TEST(EffectTemplateRetention, SpawnsHaveIndependentParticleSystemsAndUpdaters)
    {
        osg::ref_ptr<NifOsg::ParticleSystem> particles = new NifOsg::ParticleSystem;
        particles->setQuota(4);
        ASSERT_NE(particles->createParticle(nullptr), nullptr);
        osg::ref_ptr<osgParticle::ParticleSystemUpdater> updater = new osgParticle::ParticleSystemUpdater;
        updater->addParticleSystem(particles);
        osg::ref_ptr<osg::Group> source = new osg::Group;
        source->addChild(updater);
        source->addChild(particles);
        ASSERT_TRUE(SceneUtil::estimateRetainedEffectBytes(*source));
        SceneUtil::CopyOp first, second;
        osg::ref_ptr<osg::Group> a = static_cast<osg::Group*>(source->clone(first));
        osg::ref_ptr<osg::Group> b = static_cast<osg::Group*>(source->clone(second));
        auto* pa = dynamic_cast<NifOsg::ParticleSystem*>(a->getChild(1));
        auto* pb = dynamic_cast<NifOsg::ParticleSystem*>(b->getChild(1));
        auto* ua = dynamic_cast<osgParticle::ParticleSystemUpdater*>(a->getChild(0));
        auto* ub = dynamic_cast<osgParticle::ParticleSystemUpdater*>(b->getChild(0));
        ASSERT_NE(pa, nullptr);
        ASSERT_NE(pb, nullptr);
        ASSERT_NE(ua, nullptr);
        ASSERT_NE(ub, nullptr);
        ASSERT_NE(pa, pb);
        ASSERT_NE(pa, particles.get());
        ASSERT_NE(pb, particles.get());
        ASSERT_NE(ua, ub);
        EXPECT_EQ(ua->getParticleSystem(0), pa);
        EXPECT_EQ(ub->getParticleSystem(0), pb);
        EXPECT_EQ(updater->getParticleSystem(0), particles.get());
        ASSERT_NE(pa->createParticle(nullptr), nullptr);
        EXPECT_EQ(pa->numParticles(), 2);
        EXPECT_EQ(pb->numParticles(), 1);
        EXPECT_EQ(particles->numParticles(), 1);
    }

    TEST(ActorRetainedMemory, IncludesHiddenRigMorphAndRetainedSourceArrays)
    {
        osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry;
        geometry->setVertexArray(new osg::Vec3Array(65536));
        osg::ref_ptr<SceneUtil::RigGeometry> rig = new SceneUtil::RigGeometry;
        rig->setSourceGeometry(geometry);
        osg::ref_ptr<SceneUtil::MorphGeometry> morph = new SceneUtil::MorphGeometry;
        morph->setSourceGeometry(geometry);
        osg::ref_ptr<osg::Group> source = new osg::Group;
        source->addChild(rig); source->addChild(morph);
        osg::ref_ptr<osg::Group> cleaned = new osg::Group;
        SceneUtil::addTemplateRef(*cleaned, source);
        const auto bytes = SceneUtil::estimateRetainedSceneBytes(*cleaned);
        ASSERT_TRUE(bytes);
        EXPECT_GT(*bytes, 65536u * (64u + 6u * 12u));
        Resource::BoundedCache<int, osg::ref_ptr<const osg::Node>> cache(10, 1024 * 1024, 30);
        EXPECT_FALSE(cache.put(1, cleaned, *bytes, cache.generation(), 0));
        source->addChild(new osgParticle::ParticleSystem);
        EXPECT_FALSE(SceneUtil::estimateRetainedSceneBytes(*cleaned));
    }

    TEST(ActorRetainedMemory, ReusedRecipeStillProducesIndependentRigAndMorphInstances)
    {
        osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry;
        geometry->setVertexArray(new osg::Vec3Array(4));
        osg::ref_ptr<SceneUtil::RigGeometry> rig = new SceneUtil::RigGeometry;
        rig->setSourceGeometry(geometry);
        osg::ref_ptr<SceneUtil::MorphGeometry> morph = new SceneUtil::MorphGeometry;
        morph->setSourceGeometry(geometry);
        osg::ref_ptr<osg::Group> source = new osg::Group;
        source->addChild(rig); source->addChild(morph);
        SceneUtil::CopyOp aCopy, bCopy;
        osg::ref_ptr<osg::Group> a = static_cast<osg::Group*>(source->clone(aCopy));
        osg::ref_ptr<osg::Group> b = static_cast<osg::Group*>(source->clone(bCopy));
        EXPECT_NE(a->getChild(0), b->getChild(0));
        EXPECT_NE(a->getChild(1), b->getChild(1));
        EXPECT_NE(a->getChild(0), rig.get());
        a->getChild(1)->setNodeMask(0);
        EXPECT_NE(b->getChild(1)->getNodeMask(), 0);
        EXPECT_NE(source->getChild(1)->getNodeMask(), 0);
    }

    TEST(InstancePreparation, BudgetIncludesRigPrivateAttributesAndHiddenGeometry)
    {
        osg::ref_ptr<osg::Geometry> source = new osg::Geometry;
        source->setVertexArray(new osg::Vec3Array(65536));
        source->setNormalArray(new osg::Vec3Array(65536));
        const auto ordinaryBytes = SceneUtil::estimateInstanceBytes(*source);
        ASSERT_TRUE(ordinaryBytes);
        EXPECT_GE(*ordinaryBytes, 3u * 65536u * 24u);
        osg::ref_ptr<SceneUtil::RigGeometry> rig = new SceneUtil::RigGeometry;
        rig->setSourceGeometry(source);
        const auto bytes = SceneUtil::estimateInstanceBytes(*rig);
        ASSERT_TRUE(bytes);
        EXPECT_GE(*bytes, 65536u * (64u + 3u * 24u));
        osg::ref_ptr<osg::Group> many = new osg::Group;
        for (int i = 0; i < 4; ++i)
            many->addChild(rig);
        EXPECT_GT(*SceneUtil::estimateInstanceBytes(*many), 16u * 1024u * 1024u);
        osg::ref_ptr<osgParticle::ParticleSystem> particles = new osgParticle::ParticleSystem;
        EXPECT_FALSE(SceneUtil::estimateInstanceBytes(*particles));
    }

    TEST(InstancePreparation, MorphClonesPreserveSourceMetadataAcrossWorkers)
    {
        osg::ref_ptr<osg::Geometry> source = new osg::Geometry;
        source->setVertexArray(new osg::Vec3Array(64));
        source->setUserValue("fixture", 42);
        const auto originalObjects = source->getUserDataContainer()->getNumUserObjects();
        osg::ref_ptr<SceneUtil::MorphGeometry> original = new SceneUtil::MorphGeometry;
        original->setSourceGeometry(source);
        EXPECT_EQ(source->getUserDataContainer()->getNumUserObjects(), originalObjects);
        const auto bytes = SceneUtil::estimateInstanceBytes(*original);
        ASSERT_TRUE(bytes);
        EXPECT_GE(*bytes, 3u * 64u * 12u);
        std::vector<std::thread> workers;
        std::atomic_bool valid{ true };
        for (int i = 0; i < 8; ++i)
            workers.emplace_back([&] {
                for (int j = 0; j < 25; ++j)
                {
                    SceneUtil::CopyOp copy;
                    osg::ref_ptr<osg::Node> clone = static_cast<osg::Node*>(original->clone(copy));
                    int value = 0;
                    if (!source->getUserValue("fixture", value) || value != 42)
                        valid = false;
                }
            });
        for (auto& worker : workers)
            worker.join();
        EXPECT_TRUE(valid);
        EXPECT_EQ(source->getUserDataContainer()->getNumUserObjects(), originalObjects);
    }

    TEST(InstancePreparation, RetiredGraphsCanReenterCacheOutsideItsMutex)
    {
        Resource::SceneInstanceCache cache;
        struct Reentrant : osg::Group
        {
            Resource::SceneInstanceCache& cache;
            bool& destroyed;
            Reentrant(Resource::SceneInstanceCache& c, bool& d)
                : cache(c)
                , destroyed(d)
            {
            }
            ~Reentrant() override
            {
                cache.getStats();
                destroyed = true;
            }
        };
        std::atomic_bool abort{ false };
        bool baseDestroyed = false, cloneDestroyed = false;
        osg::ref_ptr<osg::Node> base = new Reentrant(cache, baseDestroyed);
        auto ticket = cache.prepare(base, { 1, 1 }, abort, 1, [&] { return new Reentrant(cache, cloneDestroyed); });
        base = nullptr;
        ticket.reset();
        cache.prune();
        EXPECT_TRUE(baseDestroyed);
        EXPECT_TRUE(cloneDestroyed);
    }
}
