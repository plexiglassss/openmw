#ifndef MWLUA_BARTERSALEFILTERBINDINGS_H
#define MWLUA_BARTERSALEFILTERBINDINGS_H

#include <sol/forward.hpp>

#include "bartersalefilters.hpp"

namespace MWLua
{
    std::string readBarterSaleFilterId(const sol::object& value);
    BarterSaleFilter readBarterSaleFilter(const sol::table& rule);
}

#endif
