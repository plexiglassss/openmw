#ifndef OPENMW_COMPONENTS_FX_DIALECT_HPP
#define OPENMW_COMPONENTS_FX_DIALECT_HPP

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "technique.hpp"

namespace Fx
{
    /// Set 0 of a pass in the Vulkan dialect.
    namespace VulkanBinding
    {
        inline constexpr std::uint32_t sData = 0;
        inline constexpr std::uint32_t sUniforms = 1;
        inline constexpr std::uint32_t sLights = 2;
        inline constexpr std::uint32_t sLastShader = 3;
        inline constexpr std::uint32_t sLastPass = 4;
        inline constexpr std::uint32_t sDepth = 5;
        inline constexpr std::uint32_t sNormals = 6;
        inline constexpr std::uint32_t sDistortion = 7;
        inline constexpr std::uint32_t sEyeAdaptation = 8;
        /// Technique samplers, then the pass's targets.
        inline constexpr std::uint32_t sFirstSampler = 9;
    }

    /// Where one loose uniform sits in the generated block.
    struct UniformSlot
    {
        /// Its index in the uniform map.
        std::size_t mUniform = 0;
        std::uint32_t mOffset = 0;
        std::uint32_t mCount = 1;
        std::uint32_t mStride = 0;
    };

    struct UniformLayout
    {
        std::vector<UniformSlot> mSlots;
        std::uint32_t mBytes = 0;
    };

    /// The std140 layout of the loose uniforms, in map order.
    UniformLayout uniformLayout(const Technique::UniformMap& uniforms);

    /// Writes the values the OpenGL path sets.
    void writeUniforms(const Technique::UniformMap& uniforms, const UniformLayout& layout, std::span<std::byte> block);

    /// What one sampler binding of a pass reads.
    struct PassSampler
    {
        std::uint32_t mBinding = 0;
        std::string mName;
        Types::SamplerType mType = Types::Texture_2D;
        /// A technique texture; otherwise a render target.
        bool mTexture = false;
        /// Its index in Technique::getTextures().
        std::size_t mIndex = 0;
    };

    /// Technique samplers, then the pass's render targets.
    std::vector<PassSampler> passSamplers(Technique& technique, const Pass& pass);

    /// Removes matching loose sampler declarations already supplied by the pass.
    /// Comments, line numbers and conflicting declarations remain unchanged.
    std::string withoutSamplerRedeclarations(std::string_view source, std::span<const PassSampler> samplers);

    /// Makes legacy scalar control-flow conditions explicit without accepting vectors.
    std::string withScalarConditions(std::string_view source);

    /// Adds mix(vecN, vecN, bool), which NVIDIA's OpenGL accepts.
    std::string withBoolMix(std::string_view source);
}

#endif
