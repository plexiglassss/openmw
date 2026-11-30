#ifndef OPENMW_COMPONENTS_DIAGNOSTICS_JSON_H
#define OPENMW_COMPONENTS_DIAGNOSTICS_JSON_H

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Diagnostics
{
    // Builds the JSON a section holds.
    class Json
    {
    public:
        Json& beginObject();
        Json& endObject();
        Json& beginArray();
        Json& endArray();

        Json& key(std::string_view name);

        Json& value(std::string_view text);
        Json& value(const char* text) { return value(std::string_view(text)); }
        Json& value(double number);
        Json& value(bool flag);
        /// Exact above 2^53, where a double rounds.
        Json& integer(std::int64_t number);
        Json& integer(std::uint64_t number);
        Json& raw(std::string_view json);

        template <class T>
        Json& pair(std::string_view name, const T& v)
        {
            return key(name).value(v);
        }

        const std::string& text() const { return mText; }

    private:
        void separate();

        std::string mText;
        std::vector<bool> mFirst;
        bool mPendingValue = false;
    };
}

#endif
