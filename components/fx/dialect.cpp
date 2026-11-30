#include "dialect.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <type_traits>

namespace Fx
{
    namespace
    {
        struct Token
        {
            std::size_t mBegin;
            std::size_t mEnd;
            std::string_view mText;
        };

        // GLSL tokens needed by the compatibility adapters. Preprocessor lines
        // and comments are opaque, so neither can manufacture a declaration.
        std::vector<Token> tokens(std::string_view source)
        {
            const auto identifier = [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'
                    || (c >= '0' && c <= '9');
            };
            std::vector<Token> result;
            for (std::size_t i = 0; i < source.size();)
            {
                if (source[i] == ' ' || source[i] == '\t' || source[i] == '\r' || source[i] == '\n')
                    ++i;
                else if (source.substr(i, 2) == "//")
                {
                    const auto end = source.find('\n', i + 2);
                    i = end == std::string_view::npos ? source.size() : end;
                }
                else if (source.substr(i, 2) == "/*")
                {
                    const auto end = source.find("*/", i + 2);
                    i = end == std::string_view::npos ? source.size() : end + 2;
                }
                else if (source[i] == '#')
                {
                    do
                    {
                        const auto end = source.find('\n', i);
                        if (end == std::string_view::npos)
                        {
                            i = source.size();
                            break;
                        }
                        std::size_t last = end;
                        if (last > i && source[last - 1] == '\r')
                            --last;
                        const bool continued = last > i && source[last - 1] == '\\';
                        i = end + 1;
                        if (!continued)
                            break;
                    } while (i < source.size());
                }
                else
                {
                    const std::size_t begin = i++;
                    if (identifier(source[begin]))
                        while (i < source.size() && identifier(source[i]))
                            ++i;
                    result.push_back({ begin, i, source.substr(begin, i - begin) });
                }
            }
            return result;
        }

        struct Std140
        {
            std::uint32_t mBytes = 0;
            std::uint32_t mAlign = 0;
        };

        template <class T>
        constexpr Std140 std140()
        {
            if constexpr (std::is_same_v<T, osg::Vec2f>)
                return { 8, 8 };
            else if constexpr (std::is_same_v<T, osg::Vec3f>)
                return { 12, 16 };
            else if constexpr (std::is_same_v<T, osg::Vec4f>)
                return { 16, 16 };
            else
                return { 4, 4 };
        }

        std::uint32_t roundUp(std::uint32_t value, std::uint32_t align)
        {
            return (value + align - 1) / align * align;
        }

        template <class T>
        void writeValue(const T& value, std::byte* at)
        {
            if constexpr (std::is_same_v<T, bool>)
            {
                const std::int32_t word = value ? 1 : 0;
                std::memcpy(at, &word, sizeof(word));
            }
            else if constexpr (std::is_same_v<T, int> || std::is_same_v<T, float>)
                std::memcpy(at, &value, sizeof(value));
            else
                std::memcpy(at, value.ptr(), sizeof(float) * T::num_components);
        }
    }

    UniformLayout uniformLayout(const Technique::UniformMap& uniforms)
    {
        UniformLayout layout;
        for (std::size_t index = 0; index < uniforms.size(); ++index)
        {
            const Types::UniformBase& uniform = *uniforms[index];
            if (uniform.mSamplerType || !uniform.isLoose())
                continue;
            std::visit(
                [&](auto&& arg) {
                    using T = typename std::decay_t<decltype(arg)>::value_type;
                    constexpr Std140 type = std140<T>();
                    UniformSlot slot;
                    slot.mUniform = index;
                    if (arg.isArray())
                    {
                        // Array elements take a vec4 each.
                        slot.mCount = static_cast<std::uint32_t>(arg.getArray().size());
                        slot.mStride = roundUp(type.mBytes, 16);
                        slot.mOffset = roundUp(layout.mBytes, 16);
                        layout.mBytes = slot.mOffset + slot.mStride * slot.mCount;
                    }
                    else
                    {
                        slot.mStride = type.mBytes;
                        slot.mOffset = roundUp(layout.mBytes, type.mAlign);
                        layout.mBytes = slot.mOffset + type.mBytes;
                    }
                    layout.mSlots.push_back(slot);
                },
                uniform.mData);
        }
        return layout;
    }

    void writeUniforms(const Technique::UniformMap& uniforms, const UniformLayout& layout, std::span<std::byte> block)
    {
        for (const UniformSlot& slot : layout.mSlots)
        {
            std::visit(
                [&](auto&& arg) {
                    // libc++ indexes vector<bool> through a proxy.
                    using T = typename std::decay_t<decltype(arg)>::value_type;
                    if (arg.isArray())
                    {
                        const std::size_t count = std::min<std::size_t>(arg.getArray().size(), slot.mCount);
                        for (std::size_t element = 0; element < count; ++element)
                            writeValue<T>(
                                arg.getArray()[element], block.data() + slot.mOffset + element * slot.mStride);
                    }
                    else
                        writeValue<T>(arg.getValue(), block.data() + slot.mOffset);
                },
                uniforms[slot.mUniform]->mData);
        }
    }

    std::vector<PassSampler> passSamplers(Technique& technique, const Pass& pass)
    {
        std::vector<PassSampler> samplers;
        std::uint32_t binding = VulkanBinding::sFirstSampler;
        for (const auto& uniform : technique.getUniformMap())
        {
            if (!uniform->mSamplerType)
                continue;
            samplers.push_back({ binding, uniform->mName, *uniform->mSamplerType, true, samplers.size() });
            ++binding;
        }
        for (const std::string& target : pass.getRenderTargets())
            if (!target.empty())
                samplers.push_back({ binding++, target, Types::Texture_2D, false, 0 });
        return samplers;
    }

    std::string withoutSamplerRedeclarations(std::string_view source, std::span<const PassSampler> samplers)
    {
        constexpr std::array<std::string_view, 3> types = { "sampler1D", "sampler2D", "sampler3D" };
        const auto parsed = tokens(source);
        std::string result(source);
        std::size_t braces = 0;
        for (std::size_t i = 0; i < parsed.size(); ++i)
        {
            if (parsed[i].mText == "{")
                ++braces;
            else if (parsed[i].mText == "}" && braces != 0)
                --braces;
            if (braces != 0 || parsed[i].mText != "uniform" || i + 3 >= parsed.size())
                continue;
            std::size_t type = i + 1;
            if (parsed[type].mText == "highp" || parsed[type].mText == "mediump"
                || parsed[type].mText == "lowp")
                ++type;
            if (type + 2 >= parsed.size() || parsed[type + 2].mText != ";")
                continue;
            // Do not remove an explicit layout or rewrite a different type.
            if (i != 0 && parsed[i - 1].mText == ")")
                continue;
            const auto match = std::find_if(samplers.begin(), samplers.end(), [&](const PassSampler& sampler) {
                return sampler.mName == parsed[type + 1].mText && types[sampler.mType] == parsed[type].mText;
            });
            if (match == samplers.end())
                continue;
            for (std::size_t token = i; token <= type + 2; ++token)
                std::fill(result.begin() + parsed[token].mBegin, result.begin() + parsed[token].mEnd, ' ');
            i = type + 2;
        }
        return result;
    }

    std::string withScalarConditions(std::string_view source)
    {
        const auto parsed = tokens(source);
        std::multimap<std::size_t, std::string, std::greater<>> edits;
        for (std::size_t i = 0; i + 1 < parsed.size(); ++i)
        {
            const bool loop = parsed[i].mText == "for";
            if ((!loop && parsed[i].mText != "if" && parsed[i].mText != "while")
                || parsed[i + 1].mText != "(")
                continue;
            std::size_t depth = 1;
            std::size_t begin = i + 2;
            std::size_t end = begin;
            std::size_t separators = 0;
            for (std::size_t j = begin; j < parsed.size(); ++j)
            {
                if (parsed[j].mText == "(")
                    ++depth;
                else if (parsed[j].mText == ")" && --depth == 0)
                {
                    if (!loop)
                        end = j;
                    break;
                }
                else if (loop && depth == 1 && parsed[j].mText == ";")
                {
                    if (separators++ == 0)
                        begin = j + 1;
                    else
                        end = j;
                }
            }
            if (depth != 0 || begin >= end || (loop && separators != 2))
                continue;
            // GLSL while/for also permit a bool declaration as the condition.
            // It cannot be wrapped as a function argument and already has bool type.
            std::size_t type = begin;
            while (type < end && (parsed[type].mText == "const" || parsed[type].mText == "highp"
                    || parsed[type].mText == "mediump" || parsed[type].mText == "lowp"))
                ++type;
            if (end > type + 2 && parsed[type].mText == "bool" && parsed[type + 2].mText == "=")
                continue;
            edits.emplace(parsed[begin].mBegin, "_omw_ScalarCondition((");
            edits.emplace(parsed[end].mBegin, "))");
        }
        std::string result(source);
        for (const auto& [offset, text] : edits)
            result.insert(offset, text);
        if (!edits.empty())
        {
            // Insert after directives/extensions, before the first declaration.
            // No vector overload: invalid vector conditions must still fail.
            result.insert(parsed.front().mBegin,
                "bool _omw_ScalarCondition(bool v) { return v; }\n"
                "bool _omw_ScalarCondition(int v) { return v != 0; }\n"
                "bool _omw_ScalarCondition(uint v) { return v != 0u; }\n"
                "bool _omw_ScalarCondition(float v) { return v != 0.0; }\n");
        }
        return result;
    }

    std::string withBoolMix(std::string_view source)
    {
        std::string result(source);
        const std::size_t line = result.find('\n', result.find("#version"));
        result.insert(line == std::string::npos ? result.size() : line + 1, "#define OMW_BOOL_MIX\n");
        return result;
    }
}
