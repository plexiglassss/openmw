#ifndef OPENMW_COMPONENTS_RESOURCE_SCENELOADER_HPP
#define OPENMW_COMPONENTS_RESOURCE_SCENELOADER_HPP

#include <components/vfs/pathutil.hpp>
#include <osg/ref_ptr>

namespace osg
{
    class Node;
}
namespace VFS
{
    class Manager;
}
namespace Resource
{
    class ImageManager;
    class NifFileManager;
    class BgsmFileManager;

    // Native scene decoding before shader generation, caching and GPU compilation.
    // Throws on failure; does not substitute an error marker. Used by SceneManager
    // and the separate asset audit to keep decoder/VFS behavior identical.
    osg::ref_ptr<osg::Node> load(VFS::Path::NormalizedView path, const VFS::Manager* vfs, ImageManager* imageManager,
        NifFileManager* nifFileManager, BgsmFileManager* materialManager);
}
#endif
