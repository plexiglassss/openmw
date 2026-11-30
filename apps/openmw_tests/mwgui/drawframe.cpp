#include <gtest/gtest.h>

#include "apps/openmw/mwgui/windowmanagerimp.hpp"

#include <osgViewer/Viewer>

namespace MWGui
{
    namespace
    {
        TEST(MWGuiDrawFrameTest, engineDrawsStartupFrames)
        {
            osg::ref_ptr<osgViewer::Viewer> viewer = new osgViewer::Viewer;
            int frames = 0;
            drawFrame(*viewer, nullptr, [&] {
                ++frames;
                return true;
            });
            EXPECT_EQ(frames, 1);
            // OSG's traversals stop a viewer without a context.
            EXPECT_FALSE(viewer->done());
        }

        TEST(MWGuiDrawFrameTest, osgDrawsWithoutVulkan)
        {
            osg::ref_ptr<osgViewer::Viewer> viewer = new osgViewer::Viewer;
            drawFrame(*viewer, nullptr, [] { return false; });
            EXPECT_TRUE(viewer->done());
        }
    }
}
