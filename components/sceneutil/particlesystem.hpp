#ifndef OPENMW_COMPONENTS_SCENEUTIL_PARTICLESYSTEM_H
#define OPENMW_COMPONENTS_SCENEUTIL_PARTICLESYSTEM_H

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include <osg/Array>
#include <osg/Matrix>
#include <osgParticle/ParticleSystem>

namespace osg
{
    class Geometry;
}

namespace SceneUtil
{
    struct ParticleQuad;
    struct ParticleView;
    struct ParticleInitial;
    struct ParticleSnapshot;
    struct ParticleBatch;
    class ParticleSimulation;

    class ParticleSystem : public osgParticle::ParticleSystem
    {
    public:
        explicit ParticleSystem(unsigned int emissionCapacity = 0);
        ParticleSystem(const ParticleSystem& copy, const osg::CopyOp& copyop);

        META_Object(SceneUtil, ParticleSystem)

        unsigned int getEmissionCapacity() const { return mEmissionCapacity; }
        void setEmissionCapacity(unsigned int capacity);
        void emitParticle(const osg::Vec3f& position, const osg::Vec3f& angle, unsigned int maximum);
        void clearParticles();
        bool supportsGpu() const;
        bool startSimulation(ParticleInitial& initial, std::function<ParticleSnapshot()> reader = {},
            std::function<void()> handoff = {});
        ParticleBatch sealSimulation();
        void setSimulationBounds(const std::shared_ptr<ParticleSimulation>& simulation, const osg::BoundingBox& bounds,
            std::uint64_t end, std::uint64_t births, unsigned int occupied);
        bool retireSimulation(const std::shared_ptr<ParticleSimulation>& simulation, std::uint64_t end);
        void stopSimulation(const ParticleSnapshot& snapshot);
        void discardSimulation();
        const std::shared_ptr<ParticleSimulation>& getSimulation() const { return mSimulation; }
        void update(double dt, osg::NodeVisitor& visitor) override;
        ParticleView particleView(const osg::Matrix& modelView, unsigned int frame) const;
        void appendQuads(std::vector<ParticleQuad>& quads, const osg::Matrix& modelView, unsigned int frame) const;
        bool buildGeometry(osg::Geometry& geometry, const osg::Matrix& modelView, unsigned int frame) const;

    protected:
        bool supportsGpuLocked() const;
        void restoreSnapshot(const ParticleSnapshot& snapshot, unsigned int capacity);

        osg::ref_ptr<osg::Vec3Array> mNormalArray;
        std::shared_ptr<ParticleSimulation> mSimulation;
        bool mSimulationCulling = true;
        unsigned int mEmissionCapacity = 0;
    };
}

#endif
