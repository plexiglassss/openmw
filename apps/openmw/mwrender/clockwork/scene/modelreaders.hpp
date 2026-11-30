#ifndef OPENMW_MWRENDER_CLOCKWORK_MODELREADERS_H
#define OPENMW_MWRENDER_CLOCKWORK_MODELREADERS_H

#include <osgDB/Registry>

#include <algorithm>
#include <string>
#include <string_view>

namespace MWRender::Clockwork
{
    // Select candidates from SceneManager's known formats and registered
    // readers. Only loading the real VFS resource establishes parse support;
    // parsing dummy filenames/streams is neither metadata nor a safe probe.
    inline bool materialModelCandidate(
        std::string_view extension, const osgDB::Registry::ReaderWriterList& readers)
    {
        if (extension == "nif")
            return true;
        constexpr std::string_view meshTypes[] = { "osg", "osgt", "osgb", "osgx", "osg2", "dae" };
        if (std::find(std::begin(meshTypes), std::end(meshTypes), extension) == std::end(meshTypes))
            return false;
        return std::any_of(readers.begin(), readers.end(), [&](const auto& reader) {
            return reader && reader->acceptsExtension(std::string(extension));
        });
    }
}

#endif
