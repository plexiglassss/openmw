#ifndef OPENMW_COMPONENTS_SHADER_SPIRVCOMPILER_H
#define OPENMW_COMPONENTS_SHADER_SPIRVCOMPILER_H

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Shader
{
    enum class SpirvStage
    {
        Vertex,
        Fragment,
        Compute,
    };

    enum class SpirvTarget
    {
        Vulkan14,
        Vulkan13,
        Vulkan12,
    };

    struct SpirvResult
    {
        std::vector<std::uint32_t> mCode;
        /// Empty on a clean compile.
        std::string mLog;
    };

    /// A vertex and fragment stage linked together.
    struct SpirvLinked
    {
        std::vector<std::uint32_t> mVertex;
        std::vector<std::uint32_t> mFragment;
        /// Empty on success.
        std::string mError;
    };

    /// Turns version 450 GLSL into SPIR-V.
    class SpirvCompiler
    {
    public:
        SpirvCompiler();
        ~SpirvCompiler();

        SpirvCompiler(const SpirvCompiler&) = delete;
        SpirvCompiler& operator=(const SpirvCompiler&) = delete;

        /// @note Logs the first error, returns nullopt.
        std::optional<SpirvResult> compile(
            SpirvStage stage, SpirvTarget target, std::string_view source, std::string_view name) const;

        /// The tokens compile() reads, without line markers; nullopt on errors.
        std::optional<std::string> preprocess(SpirvStage stage, SpirvTarget target, std::string_view source) const;

        /// Matches varyings by name; keeps declared bindings.
        /// @note Returns errors unlogged; the caller reports them.
        SpirvLinked compileLinked(
            SpirvTarget target, std::string_view vertex, std::string_view fragment, std::string_view name) const;
    };

    /// Names the glslang build and the compile options.
    std::string getSpirvCompilerVersion();

    /// True when a glslang SPIR-V log holds an error.
    bool reportsSpirvError(std::string_view log);

    /// Declared specialization IDs below 32; unknown keeps all.
    std::uint32_t spirvSpecializations(std::span<const std::uint32_t> code);

    /// Walks instructions until visit stops; false when malformed or empty.
    template <class Visit>
    bool visitInstructions(std::span<const std::uint32_t> code, Visit&& visit)
    {
        constexpr std::size_t headerWords = 5;
        if (code.size() <= headerWords)
            return false;
        for (std::size_t at = headerWords; at < code.size();)
        {
            const std::uint32_t count = code[at] >> 16;
            if (count == 0 || count > code.size() - at)
                return false;
            if (!visit(code[at] & 0xffffu, code.subspan(at + 1, count - 1)))
                return true;
            at += count;
        }
        return true;
    }
}

#endif
