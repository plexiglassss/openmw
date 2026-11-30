#ifndef OPENMW_COMPONENTS_RESOURCE_STATS_H
#define OPENMW_COMPONENTS_RESOURCE_STATS_H

#include <osgViewer/ViewerEventHandlers>

#include <cstddef>
#include <span>
#include <string>
#include <vector>

namespace osgViewer
{
    class ViewerBase;
}

namespace osg
{
    class Switch;
}

namespace osgText
{
    class Font;
}

namespace VFS
{
    class Manager;
}

namespace Resource
{
    /// The frame profiler's layout, in its own units.
    struct ProfilerLayout
    {
        float mWidth = 0;
        float mHeight = 0;
        float mLeft = 0;
        float mCharacterSize = 0;
        float mLineHeight = 0;
        /// Where the timeline's first frame starts.
        float mStartBlocks = 0;
        /// Timeline units per second.
        double mBlockMultiplier = 0;
        /// Frames the timeline shows.
        std::size_t mBlocks = 0;
    };

    /// One timed line of the frame profiler.
    struct StatsLine
    {
        std::string mLabel;
        osg::Vec4f mTextColour;
        /// Seconds, averaged over the stats window.
        std::string mTaken;
        /// The camera's stats hold it, not the viewer's.
        bool mCamera = false;
        osg::Vec4f mBarColour;
        /// Seconds since the viewer started.
        std::string mBegin;
        std::string mEnd;
        osg::Vec4f mGraphColour;
        /// The line graph's top, zero for no graph.
        float mGraphMax = 0;
    };

    /// The resource display's layout, in its own units.
    struct ResourceLayout
    {
        float mWidth = 0;
        float mHeight = 0;
        float mCharacterSize = 0;
        float mMargin = 0;
        float mSpacing = 0;
        std::size_t mPageSize = 0;
    };

    class Profiler : public osgViewer::StatsHandler
    {
    public:
        /// @param ownScene False when another renderer draws it.
        explicit Profiler(bool offlineCollect, const VFS::Manager& vfs, bool ownScene = true);

        bool handle(const osgGA::GUIEventAdapter& ea, osgGA::GUIActionAdapter& aa) override;

        /// The shown level, zero when closed.
        int level() const { return _statsType; }

        /// The detail level past the classic ones, or zero.
        int detail() const { return mDetail; }

        ProfilerLayout layout() const;

        /// The timed lines in classic order.
        std::vector<StatsLine> timeLines() const;

        osgText::Font* font() const { return mTextFont.get(); }

    private:
        void setUpFonts();

        bool mInitFonts = false;
        bool mOfflineCollect;
        bool mOwnScene;
        int mDetail = 0;
        osg::ref_ptr<osgText::Font> mTextFont;
    };

    class StatsHandler : public osgGA::GUIEventHandler
    {
    public:
        /// @param ownScene False when another renderer draws it.
        explicit StatsHandler(bool offlineCollect, const VFS::Manager& vfs, bool ownScene = true);

        bool handle(const osgGA::GUIEventAdapter& ea, osgGA::GUIActionAdapter& aa) override;

        /** Get the keyboard and mouse usage of this manipulator.*/
        void getUsage(osg::ApplicationUsage& usage) const override;

        /// The shown page from one, zero when closed.
        std::size_t page() const { return mPage; }

        std::span<const std::string> statNames() const { return mStatNames; }

    private:
        unsigned mPage = 0;
        bool mInitialized = false;
        bool mOfflineCollect;
        bool mOwnScene;
        osg::ref_ptr<osg::Switch> mSwitch;
        osg::ref_ptr<osg::Camera> mCamera;
        osg::ref_ptr<osgText::Font> mTextFont;
        std::vector<std::string> mStatNames;

        void setWindowSize(int w, int h);

        void toggle(osgViewer::ViewerBase& viewer);

        void setUpHUDCamera(osgViewer::ViewerBase& viewer);

        void setUpScene(osgViewer::ViewerBase& viewer);
    };

    void collectStatistics(osgViewer::ViewerBase& viewer);

    ResourceLayout resourceLayout();
}

#endif
