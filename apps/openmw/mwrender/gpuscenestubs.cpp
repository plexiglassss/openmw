#include "gpusceneinternal.hpp"

// Device entry points the Vulkan device fills
namespace MWRender
{
#ifndef OPENMW_USE_VULKAN
    bool GpuScene::runSkin(const std::vector<GpuSkinTask>&, std::uint32_t)
    {
        return false;
    }

    bool GpuScene::readsUvSets(const osg::Program&)
    {
        return false;
    }

    // Without the device, particles keep their CPU path.
    std::shared_ptr<GpuScene::ParticleStorage> GpuScene::reserveParticles(SceneUtil::ParticleSystem&, const char**)
    {
        return nullptr;
    }

    void GpuScene::restoreParticles() {}

    void GpuScene::restoreParticles(const std::shared_ptr<ParticleStorage>&, bool) {}

    void GpuScene::applyParticleBounds(ParticleEntry&) {}

    bool GpuScene::retireParticles(ParticleEntry&, bool)
    {
        return false;
    }

#endif
}
