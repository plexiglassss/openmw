#include "glextensions.hpp"

#include <optional>

#include <osg/GraphicsContext>

#include <atomic>
#include <mutex>

namespace SceneUtil
{
    namespace
    {
        std::set<osg::observer_ptr<osg::GLExtensions>> sGLExtensions;
        std::atomic_bool sGpuSkinning{ false };
        bool sCapabilitiesInitialized = false;
        std::mutex sCapabilitiesMutex;
        osg::GLExtensions* sActiveExtensions = nullptr;

        class GLExtensionsObserver : public osg::Observer
        {
        public:
            static GLExtensionsObserver sInstance;

            ~GLExtensionsObserver() override
            {
                for (auto& ptr : sGLExtensions)
                {
                    osg::ref_ptr<osg::GLExtensions> ref;
                    if (ptr.lock(ref))
                        ref->removeObserver(this);
                }
            }

            void objectDeleted(void* referenced) override
            {
                sGLExtensions.erase(static_cast<osg::GLExtensions*>(referenced));
                if (sActiveExtensions == referenced)
                    sActiveExtensions = sGLExtensions.empty() ? nullptr : sGLExtensions.begin()->get();
            }
        };

        // construct after sGLExtensions so this gets destroyed first.
        GLExtensionsObserver GLExtensionsObserver::sInstance{};
    }

    bool glExtensionsReady()
    {
        return sActiveExtensions != nullptr;
    }

    bool supportsGpuSkinning()
    {
        return sGpuSkinning.load(std::memory_order_acquire);
    }

    osg::GLExtensions& getGLExtensions()
    {
        if (sActiveExtensions == nullptr)
            throw std::runtime_error(
                "GetGLExtensionsOperation was not used when the current context was created or there is no current "
                "context");
        return *sActiveExtensions;
    }

    void setGLExtensions(osg::GLExtensions* extensions)
    {
        if (extensions != nullptr)
        {
            auto [itr, _] = sGLExtensions.emplace(extensions);
            (*itr)->addObserver(&GLExtensionsObserver::sInstance);
        }
        sActiveExtensions = extensions;
    }

    void closeContext(osg::GraphicsContext& context)
    {
        const osg::State* const state = context.getState();
        const std::optional<unsigned int> id = state != nullptr ? std::optional(state->getContextID()) : std::nullopt;
        context.close(true);
        // Objects hold GL names and programs for this id.
        if (id.has_value())
            osg::GraphicsContext::incrementContextIDUsageCount(*id);
    }

    GetGLExtensionsOperation::GetGLExtensionsOperation()
        : GraphicsOperation("GetGLExtensionsOperation", false)
    {
    }

    void GetGLExtensionsOperation::operator()(osg::GraphicsContext* graphicsContext)
    {
        const std::lock_guard lock(sCapabilitiesMutex);
        auto* extensions = graphicsContext->getState()->get<osg::GLExtensions>();
        setGLExtensions(extensions);
        // Query with a current GL context, before background model loaders are started.
        // Leave ample room beyond the 64-matrix palette for lighting, stereo and material uniforms.
        GLint uniforms = 0;
        GLint attributes = 0;
        if (extensions->isGlslSupported)
        {
            glGetIntegerv(GL_MAX_VERTEX_UNIFORM_COMPONENTS, &uniforms);
            glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &attributes);
        }
        const bool supported = extensions->glslLanguageVersion >= 1.2f && uniforms >= 4096 && attributes >= 16;
        sGpuSkinning.store(supported && (!sCapabilitiesInitialized || sGpuSkinning.load()), std::memory_order_release);
        sCapabilitiesInitialized = true;
    }
}
