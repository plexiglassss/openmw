#include "dialect.hpp"

#include <algorithm>
#include <cstring>
#include <type_traits>

namespace Fx
{
    namespace
    {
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

    std::string withBoolMix(std::string_view source)
    {
        std::string result(source);
        const std::size_t line = result.find('\n', result.find("#version"));
        result.insert(line == std::string::npos ? result.size() : line + 1, "#define OMW_BOOL_MIX\n");
        return result;
    }
}
