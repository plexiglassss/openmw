#ifndef OPENMW_COMPONENTS_MISC_OSGUSERVALUES_H
#define OPENMW_COMPONENTS_MISC_OSGUSERVALUES_H

#include <string>

namespace Misc
{
    struct OsgUserValues
    {
        static const std::string sFileHash;
        static const std::string sXSoftEffect;
        /// A flora mesh's alpha state: its leaves and fronds.
        static const std::string sFoliage;
        /// An environment map showing an enchantment's glow.
        static const std::string sGlow;
    };
}

#endif
