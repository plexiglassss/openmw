#include "json.hpp"

#include <array>
#include <charconv>
#include <cmath>
#include <cstdio>

namespace Diagnostics
{
    namespace
    {
        /// Byte count of the valid sequence starting there, or zero.
        std::size_t utf8Length(std::string_view text, std::size_t at)
        {
            const auto byte = [&](std::size_t offset) {
                return at + offset < text.size() ? static_cast<unsigned char>(text[at + offset]) : 0u;
            };
            const unsigned lead = byte(0);
            std::size_t length = 0;
            unsigned low = 0x80;
            unsigned high = 0xbf;
            if (lead >= 0xc2 && lead <= 0xdf)
                length = 2;
            else if (lead >= 0xe0 && lead <= 0xef)
            {
                length = 3;
                low = lead == 0xe0 ? 0xa0 : 0x80;
                high = lead == 0xed ? 0x9f : 0xbf;
            }
            else if (lead >= 0xf0 && lead <= 0xf4)
            {
                length = 4;
                low = lead == 0xf0 ? 0x90 : 0x80;
                high = lead == 0xf4 ? 0x8f : 0xbf;
            }
            else
                return 0;
            if (byte(1) < low || byte(1) > high)
                return 0;
            for (std::size_t offset = 2; offset < length; ++offset)
                if (byte(offset) < 0x80 || byte(offset) > 0xbf)
                    return 0;
            return length;
        }

        std::string jsonQuote(std::string_view text)
        {
            std::string out;
            out.reserve(text.size() + 2);
            out.push_back('"');
            for (std::size_t at = 0; at < text.size(); ++at)
            {
                const char c = text[at];
                // Invalid UTF-8 becomes the replacement character.
                if (static_cast<unsigned char>(c) >= 0x80)
                {
                    const std::size_t length = utf8Length(text, at);
                    if (length == 0)
                        out += "\xef\xbf\xbd";
                    else
                    {
                        out += text.substr(at, length);
                        at += length - 1;
                    }
                    continue;
                }
                switch (c)
                {
                    case '"':
                        out += "\\\"";
                        break;
                    case '\\':
                        out += "\\\\";
                        break;
                    case '\n':
                        out += "\\n";
                        break;
                    case '\r':
                        out += "\\r";
                        break;
                    case '\t':
                        out += "\\t";
                        break;
                    default:
                        if (static_cast<unsigned char>(c) < 0x20)
                        {
                            std::array<char, 8> buffer{};
                            std::snprintf(buffer.data(), buffer.size(), "\\u%04x", static_cast<unsigned char>(c));
                            out += buffer.data();
                        }
                        else
                            out.push_back(c);
                }
            }
            out.push_back('"');
            return out;
        }
    }

    void Json::separate()
    {
        if (mPendingValue)
        {
            mPendingValue = false;
            return;
        }
        if (mFirst.empty())
            return;
        if (mFirst.back())
            mFirst.back() = false;
        else
            mText.push_back(',');
    }

    Json& Json::beginObject()
    {
        separate();
        mText.push_back('{');
        mFirst.push_back(true);
        return *this;
    }

    Json& Json::endObject()
    {
        mText.push_back('}');
        mFirst.pop_back();
        return *this;
    }

    Json& Json::beginArray()
    {
        separate();
        mText.push_back('[');
        mFirst.push_back(true);
        return *this;
    }

    Json& Json::endArray()
    {
        mText.push_back(']');
        mFirst.pop_back();
        return *this;
    }

    Json& Json::key(std::string_view name)
    {
        separate();
        mText += jsonQuote(name);
        mText.push_back(':');
        mPendingValue = true;
        return *this;
    }

    Json& Json::value(std::string_view text)
    {
        separate();
        mText += jsonQuote(text);
        return *this;
    }

    Json& Json::value(double number)
    {
        separate();
        if (!std::isfinite(number))
            mText += "null";
        else
        {
            // Integers stay plain; others take the shortest exact text.
            std::array<char, 32> buffer{};
            char* const end = buffer.data() + buffer.size();
            const bool integral = std::trunc(number) == number && std::abs(number) < 0x1p63;
            const std::to_chars_result result = integral
                ? std::to_chars(buffer.data(), end, static_cast<std::int64_t>(number))
                : std::to_chars(buffer.data(), end, number);
            mText.append(buffer.data(), result.ptr);
        }
        return *this;
    }

    Json& Json::value(bool flag)
    {
        separate();
        mText += flag ? "true" : "false";
        return *this;
    }

    Json& Json::integer(std::int64_t number)
    {
        separate();
        mText += std::to_string(number);
        return *this;
    }

    Json& Json::integer(std::uint64_t number)
    {
        separate();
        mText += std::to_string(number);
        return *this;
    }

    Json& Json::raw(std::string_view json)
    {
        separate();
        mText += json;
        return *this;
    }
}
