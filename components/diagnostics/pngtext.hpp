#ifndef OPENMW_COMPONENTS_DIAGNOSTICS_PNGTEXT_H
#define OPENMW_COMPONENTS_DIAGNOSTICS_PNGTEXT_H

#include <string>
#include <string_view>

namespace Diagnostics
{
    // Adds a PNG tEXt comment after IHDR.
    std::string insertPngComment(std::string_view png, std::string_view comment);

    // Adds a JPEG COM comment after SOI.
    std::string insertJpegComment(std::string_view jpeg, std::string_view comment);
}

#endif
