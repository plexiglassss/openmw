#include <components/sceneutil/glextensions.hpp>

#include <osg/GraphicsContext>
#include <osg/State>

#include <gtest/gtest.h>

namespace
{
    // A context without GL: closing it skips the object deletion.
    class TestContext final : public osg::GraphicsContext
    {
    public:
        TestContext()
        {
            setState(new osg::State);
            getState()->setGraphicsContext(this);
            getState()->setContextID(osg::GraphicsContext::createNewContextID());
        }

        unsigned id() const { return getState()->getContextID(); }

        bool valid() const override { return true; }
        bool realizeImplementation() override { return true; }
        bool isRealizedImplementation() const override { return true; }
        void closeImplementation() override {}
        bool makeCurrentImplementation() override { return false; }
        bool makeContextCurrentImplementation(osg::GraphicsContext*) override { return false; }
        bool releaseContextImplementation() override { return true; }
        void bindPBufferToTextureImplementation(GLenum) override {}
        void swapBuffersImplementation() override {}
    };

    TEST(SceneUtilCloseContext, keepsClosedIdFromReuse)
    {
        osg::ref_ptr<TestContext> first = new TestContext;
        const unsigned id = first->id();
        SceneUtil::closeContext(*first);
        first = nullptr;

        // Objects hold per-context state for the closed id.
        osg::ref_ptr<TestContext> second = new TestContext;
        EXPECT_NE(second->id(), id);
        SceneUtil::closeContext(*second);
    }
}
