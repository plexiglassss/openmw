#ifndef OPENMW_COMPONENTS_SCENEUTIL_OCCLUSIONDISKCACHE_H
#define OPENMW_COMPONENTS_SCENEUTIL_OCCLUSIONDISKCACHE_H

#include "occlusionplanes.hpp"

#include <osg/ref_ptr>

#include <filesystem>
#include <iosfwd>
#include <string>
#include <string_view>
#include <unordered_map>

namespace SceneUtil
{
    // Extraction depends on NIF content, not its location. A null entry means a successfully parsed
    // file had no usable planes. Missing and unreadable files are never remembered.
    using OcclusionDiskCache = std::unordered_map<std::string, osg::ref_ptr<OcclusionPlaneSet>>;

    /// Same binary key as Nif::Reader and OcclusionPlaneSet::matches. Rewinds the VFS stream.
    std::string occlusionFileHash(std::string_view name, std::istream& stream);

    /// Returns an empty cache on cold starts or format/option changes. Throws on corruption or I/O errors.
    OcclusionDiskCache readOcclusionCache(
        const std::filesystem::path& path, bool directionalArea, bool supplementalMeshes);

    void writeOcclusionCache(
        const std::filesystem::path& path, const OcclusionDiskCache& entries, bool supplementalMeshes);
}

#endif
