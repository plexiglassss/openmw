#include "blockrecord.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <utility>

#include <osg/Matrixf>
#include <osg/StateSet>
#include <osg/Uniform>
#include <osg/Vec2f>
#include <osg/Vec3f>
#include <osg/Vec4f>

#include <components/debug/debuglog.hpp>
#include <components/shader/spirvcompiler.hpp>
#include <components/vulkan/bindings.hpp>

namespace MWRender::Clockwork
{
    namespace
    {
        constexpr std::uint32_t sOpMemberName = 6;
        constexpr std::uint32_t sOpDecorate = 71;
        constexpr std::uint32_t sOpMemberDecorate = 72;
        constexpr std::uint32_t sOpTypeBool = 20;
        constexpr std::uint32_t sOpTypeInt = 21;
        constexpr std::uint32_t sOpTypeFloat = 22;
        constexpr std::uint32_t sOpTypeVector = 23;
        constexpr std::uint32_t sOpTypeMatrix = 24;
        constexpr std::uint32_t sOpTypeStruct = 30;
        constexpr std::uint32_t sOpTypePointer = 32;
        constexpr std::uint32_t sOpVariable = 59;
        constexpr std::uint32_t sOpLoad = 61;
        constexpr std::uint32_t sDecorateBinding = 33;
        constexpr std::uint32_t sDecorateSet = 34;
        constexpr std::uint32_t sDecorateOffset = 35;
        constexpr std::uint32_t sPassSet = 2;
        /// A vec4 column keeps matrices contiguous.
        constexpr std::uint32_t sColumnBytes = 16;

        using MemberKey = std::pair<std::uint32_t, std::uint32_t>;

        /// What one module declares about its blocks.
        struct Module
        {
            std::map<std::uint32_t, std::vector<std::uint32_t>> mStructs;
            std::map<MemberKey, std::string> mNames;
            std::map<MemberKey, std::uint32_t> mOffsets;
            std::map<std::uint32_t, std::uint32_t> mPointers;
            std::map<std::uint32_t, std::uint32_t> mSizes;
            std::map<std::uint32_t, std::uint32_t> mSets;
            std::map<std::uint32_t, std::uint32_t> mBindings;
            std::vector<MemberKey> mVariables;
        };

        std::string readString(std::span<const std::uint32_t> words)
        {
            std::string text;
            for (const std::uint32_t word : words)
            {
                for (int byte = 0; byte < 4; ++byte)
                {
                    const char letter = static_cast<char>((word >> (byte * 8)) & 0xff);
                    if (letter == '\0')
                        return text;
                    text.push_back(letter);
                }
            }
            return text;
        }

        void readModule(std::span<const std::uint32_t> words, Module& module)
        {
            Shader::visitInstructions(words, [&](std::uint32_t opcode, std::span<const std::uint32_t> operands) {
                switch (opcode)
                {
                    case sOpMemberName:
                        if (operands.size() >= 3)
                            module.mNames[{ operands[0], operands[1] }] = readString(operands.subspan(2));
                        break;
                    case sOpDecorate:
                        if (operands.size() >= 3 && operands[1] == sDecorateSet)
                            module.mSets[operands[0]] = operands[2];
                        else if (operands.size() >= 3 && operands[1] == sDecorateBinding)
                            module.mBindings[operands[0]] = operands[2];
                        break;
                    case sOpMemberDecorate:
                        if (operands.size() >= 4 && operands[2] == sDecorateOffset)
                            module.mOffsets[{ operands[0], operands[1] }] = operands[3];
                        break;
                    case sOpTypeBool:
                        if (!operands.empty())
                            module.mSizes[operands[0]] = 4;
                        break;
                    case sOpTypeInt:
                    case sOpTypeFloat:
                        if (operands.size() >= 2)
                            module.mSizes[operands[0]] = operands[1] / 8;
                        break;
                    case sOpTypeVector:
                        if (operands.size() >= 3)
                            module.mSizes[operands[0]] = module.mSizes[operands[1]] * operands[2];
                        break;
                    case sOpTypeMatrix:
                        if (operands.size() >= 3)
                            module.mSizes[operands[0]]
                                = module.mSizes[operands[1]] == sColumnBytes ? sColumnBytes * operands[2] : 0;
                        break;
                    case sOpTypeStruct:
                        if (!operands.empty())
                            module.mStructs[operands[0]]
                                = std::vector<std::uint32_t>(operands.begin() + 1, operands.end());
                        break;
                    case sOpTypePointer:
                        if (operands.size() >= 3)
                            module.mPointers[operands[0]] = operands[2];
                        break;
                    case sOpVariable:
                        if (operands.size() >= 2)
                            module.mVariables.push_back({ operands[1], operands[0] });
                        break;
                    default:
                        break;
                }
                return true;
            });
        }

        /// The record slice one binding writes into.
        std::uint32_t blockBase(std::uint32_t binding)
        {
            if (binding == Vulkan::Bindings::sBlockVertex)
                return 0;
            if (binding == Vulkan::Bindings::sBlockFragment)
                return sBlockStride;
            return sBlockStride * 2;
        }

        void addMembers(const Module& module, BlockLayout& layout)
        {
            for (const auto& [variable, pointer] : module.mVariables)
            {
                const auto set = module.mSets.find(variable);
                const auto binding = module.mBindings.find(variable);
                if (set == module.mSets.end() || binding == module.mBindings.end() || set->second != sPassSet)
                    continue;
                if (binding->second < Vulkan::Bindings::sBlockVertex
                    || binding->second > Vulkan::Bindings::sBlockParticle)
                    continue;
                const auto target = module.mPointers.find(pointer);
                if (target == module.mPointers.end())
                    continue;
                const auto block = module.mStructs.find(target->second);
                if (block == module.mStructs.end())
                    continue;
                const std::uint32_t base = blockBase(binding->second);
                for (std::uint32_t index = 0; index < block->second.size(); ++index)
                {
                    const auto name = module.mNames.find({ target->second, index });
                    const auto offset = module.mOffsets.find({ target->second, index });
                    const auto bytes = module.mSizes.find(block->second[index]);
                    if (name == module.mNames.end() || offset == module.mOffsets.end())
                        continue;
                    // A layout builds once per program.
                    if (bytes == module.mSizes.end() || bytes->second == 0)
                    {
                        Log(Debug::Warning) << "Block member " << name->second << " has no size and reads zero";
                        continue;
                    }
                    if (offset->second + bytes->second > sBlockStride)
                    {
                        Log(Debug::Warning) << "Block member " << name->second << " passes the stride and reads zero";
                        continue;
                    }
                    layout.push_back(BlockMember{ name->second, base + offset->second, bytes->second });
                }
            }
        }
    }

    std::size_t readUniform(const osg::Uniform& uniform, std::span<std::byte> value)
    {
        switch (uniform.getType())
        {
            case osg::Uniform::FLOAT:
            {
                float scalar = 0;
                uniform.get(scalar);
                std::memcpy(value.data(), &scalar, sizeof(scalar));
                return sizeof(scalar);
            }
            case osg::Uniform::INT:
            {
                int scalar = 0;
                uniform.get(scalar);
                std::memcpy(value.data(), &scalar, sizeof(scalar));
                return sizeof(scalar);
            }
            case osg::Uniform::BOOL:
            {
                bool flag = false;
                uniform.get(flag);
                const std::uint32_t scalar = flag ? 1u : 0u;
                std::memcpy(value.data(), &scalar, sizeof(scalar));
                return sizeof(scalar);
            }
            case osg::Uniform::FLOAT_VEC2:
            {
                osg::Vec2f vector;
                uniform.get(vector);
                std::memcpy(value.data(), vector.ptr(), sizeof(float) * 2);
                return sizeof(float) * 2;
            }
            case osg::Uniform::FLOAT_VEC3:
            {
                osg::Vec3f vector;
                uniform.get(vector);
                std::memcpy(value.data(), vector.ptr(), sizeof(float) * 3);
                return sizeof(float) * 3;
            }
            case osg::Uniform::FLOAT_VEC4:
            {
                osg::Vec4f vector;
                uniform.get(vector);
                std::memcpy(value.data(), vector.ptr(), sizeof(float) * 4);
                return sizeof(float) * 4;
            }
            case osg::Uniform::FLOAT_MAT4:
            {
                osg::Matrixf matrix;
                uniform.get(matrix);
                std::memcpy(value.data(), matrix.ptr(), sizeof(float) * 16);
                return sizeof(float) * 16;
            }
            default:
                return 0;
        }
    }

    BlockLayout blockLayout(std::span<const std::uint32_t> vertex, std::span<const std::uint32_t> fragment)
    {
        BlockLayout layout;
        Module module;
        readModule(vertex, module);
        addMembers(module, layout);
        Module other;
        readModule(fragment, other);
        addMembers(other, layout);
        return layout;
    }

    void writeBlocks(
        const BlockLayout& layout, const osg::StateSet& bucket, const osg::StateSet* root, std::span<std::byte> record)
    {
        for (const BlockMember& member : layout)
        {
            const osg::Uniform* uniform = bucket.getUniform(member.mName);
            if (uniform == nullptr && root != nullptr)
                uniform = root->getUniform(member.mName);
            if (uniform == nullptr || member.mOffset + member.mBytes > record.size())
                continue;
            std::array<std::byte, 64> value{};
            const std::size_t bytes = readUniform(*uniform, value);
            if (bytes == 0)
                continue;
            std::memcpy(record.data() + member.mOffset, value.data(), std::min<std::size_t>(bytes, member.mBytes));
        }
    }

    bool readsBinding(std::span<const std::uint32_t> module, std::uint32_t set, std::uint32_t binding)
    {
        std::map<std::uint32_t, std::uint32_t> sets;
        std::map<std::uint32_t, std::uint32_t> bindings;
        bool reads = false;
        Shader::visitInstructions(module, [&](std::uint32_t opcode, std::span<const std::uint32_t> operands) {
            if (opcode == sOpDecorate && operands.size() >= 3 && operands[1] == sDecorateSet)
                sets[operands[0]] = operands[2];
            else if (opcode == sOpDecorate && operands.size() >= 3 && operands[1] == sDecorateBinding)
                bindings[operands[0]] = operands[2];
            // Unused variables stay declared; only a load reads one.
            if (opcode == sOpLoad && operands.size() >= 3)
            {
                const auto found = sets.find(operands[2]);
                const auto slot = bindings.find(operands[2]);
                reads
                    = found != sets.end() && found->second == set && slot != bindings.end() && slot->second == binding;
            }
            return !reads;
        });
        return reads;
    }
}
