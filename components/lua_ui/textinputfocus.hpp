#ifndef COMPONENTS_LUA_UI_TEXTINPUTFOCUS_HPP
#define COMPONENTS_LUA_UI_TEXTINPUTFOCUS_HPP

#include <MyGUI_EditBox.h>
#include "widget.hpp"

namespace LuaUi
{
    // MyGUI may focus the skin's child/client rather than the Lua wrapper.
    // Static paragraph labels must not capture input.
    inline bool isTextInputFocus(MyGUI::Widget* widget)
    {
        for (; widget; widget = widget->getParent())
        {
            if (auto* edit = widget->castType<MyGUI::EditBox>(false))
                return !edit->getEditStatic();
            if (auto* extension = dynamic_cast<WidgetExtension*>(widget); extension && extension->isTextInput())
                return true;
        }
        return false;
    }
}
#endif
