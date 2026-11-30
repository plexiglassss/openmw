#include "spirvcompiler.hpp"

#include <algorithm>
#include <format>
#include <memory>
#include <mutex>
#include <utility>

#include <glslang/Public/ResourceLimits.h>
#include <glslang/Public/ShaderLang.h>
#if __has_include(<SPIRV/GlslangToSpv.h>)
#include <SPIRV/GlslangToSpv.h>
#else
#include <glslang/SPIRV/GlslangToSpv.h>
#endif

#include <components/debug/debuglog.hpp>

namespace
{
    std::mutex sProcessMutex;
    int sProcessUsers = 0;

    EShLanguage getLanguage(Shader::SpirvStage stage)
    {
        switch (stage)
        {
            case Shader::SpirvStage::Vertex:
                return EShLangVertex;
            case Shader::SpirvStage::Fragment:
                return EShLangFragment;
            case Shader::SpirvStage::Compute:
                return EShLangCompute;
        }
        return EShLangVertex;
    }

    glslang::EShTargetClientVersion getClientVersion(Shader::SpirvTarget target)
    {
        switch (target)
        {
            case Shader::SpirvTarget::Vulkan14:
                return glslang::EShTargetVulkan_1_4;
            case Shader::SpirvTarget::Vulkan13:
                return glslang::EShTargetVulkan_1_3;
            case Shader::SpirvTarget::Vulkan12:
                return glslang::EShTargetVulkan_1_2;
        }
        return glslang::EShTargetVulkan_1_4;
    }

    glslang::EShTargetLanguageVersion getSpirvVersion(Shader::SpirvTarget target)
    {
        if (target == Shader::SpirvTarget::Vulkan12)
            return glslang::EShTargetSpv_1_5;
        return glslang::EShTargetSpv_1_6;
    }

    /// The macros and dialect every compile and preprocess shares.
    void setEnvironment(glslang::TShader& shader, EShLanguage language, Shader::SpirvTarget target)
    {
        if (target == Shader::SpirvTarget::Vulkan12)
            shader.setPreamble("#define OPENMW_VULKAN12 1\n");
        // The dialect version is GL_KHR_vulkan_glsl's 100.
        shader.setEnvInput(glslang::EShSourceGlsl, language, glslang::EShClientVulkan, 100);
        shader.setEnvClient(glslang::EShClientVulkan, getClientVersion(target));
        shader.setEnvTarget(glslang::EShTargetSpv, getSpirvVersion(target));
    }

    void append(std::string& log, const char* text)
    {
        if (text == nullptr || *text == '\0')
            return;
        if (!log.empty() && log.back() != '\n')
            log += '\n';
        log += text;
    }

    std::string_view firstLine(std::string_view log)
    {
        const std::size_t error = log.find("ERROR: ");
        const std::size_t start = error == std::string_view::npos ? log.find_first_not_of(" \n\t") : error;
        if (start == std::string_view::npos)
            return {};
        const std::size_t end = log.find('\n', start);
        return log.substr(start, end == std::string_view::npos ? end : end - start);
    }
}

namespace Shader
{
    std::uint32_t spirvSpecializations(std::span<const std::uint32_t> code)
    {
        constexpr std::uint32_t opFunction = 54;
        constexpr std::uint32_t opDecorate = 71;
        constexpr std::uint32_t specId = 1;
        std::uint32_t mask = 0;
        const bool valid = visitInstructions(code, [&](std::uint32_t opcode, std::span<const std::uint32_t> operands) {
            if (opcode == opDecorate && operands.size() >= 3 && operands[1] == specId && operands[2] < 32)
                mask |= 1u << operands[2];
            return opcode != opFunction;
        });
        return valid ? mask : ~0u;
    }

    SpirvCompiler::SpirvCompiler()
    {
        const std::lock_guard lock(sProcessMutex);
        if (sProcessUsers++ == 0)
            glslang::InitializeProcess();
    }

    SpirvCompiler::~SpirvCompiler()
    {
        const std::lock_guard lock(sProcessMutex);
        if (--sProcessUsers == 0)
            glslang::FinalizeProcess();
    }

    std::optional<SpirvResult> SpirvCompiler::compile(
        SpirvStage stage, SpirvTarget target, std::string_view source, std::string_view name) const
    {
        const EShLanguage language = getLanguage(stage);
        const char* text = source.data();
        const int length = static_cast<int>(source.size());
        const std::string shaderName(name);
        const char* names = shaderName.c_str();

        glslang::TShader shader(language);
        shader.setStringsWithLengthsAndNames(&text, &length, &names, 1);
        setEnvironment(shader, language, target);
        // The profile sets every binding and location.
        shader.setAutoMapBindings(false);
        shader.setAutoMapLocations(false);

        const EShMessages messages = static_cast<EShMessages>(EShMsgSpvRules | EShMsgVulkanRules);
        std::string log;
        if (!shader.parse(GetDefaultResources(), 450, false, messages))
        {
            append(log, shader.getInfoLog());
            append(log, shader.getInfoDebugLog());
            Log(Debug::Error) << "Shader " << name << " failed to compile: " << firstLine(log);
            return std::nullopt;
        }

        glslang::TProgram program;
        program.addShader(&shader);
        if (!program.link(messages))
        {
            append(log, program.getInfoLog());
            append(log, program.getInfoDebugLog());
            Log(Debug::Error) << "Shader " << name << " failed to link: " << firstLine(log);
            return std::nullopt;
        }

        glslang::SpvOptions options;
        options.validate = true;
        options.disableOptimizer = false;
        options.optimizeSize = true;
        spv::SpvBuildLogger logger;
        SpirvResult result;
        glslang::GlslangToSpv(*program.getIntermediate(language), result.mCode, &logger, &options);
        const std::string logged = logger.getAllMessages();
        append(log, shader.getInfoLog());
        append(log, logged.c_str());
        // spirv-val reports through the logger and keeps the code.
        if (result.mCode.empty() || reportsSpirvError(logged))
        {
            Log(Debug::Error) << "Shader " << name << " produced no valid SPIR-V: " << firstLine(log);
            return std::nullopt;
        }
        result.mLog = std::move(log);
        return result;
    }

    std::optional<std::string> SpirvCompiler::preprocess(
        SpirvStage stage, SpirvTarget target, std::string_view source) const
    {
        const EShLanguage language = getLanguage(stage);
        const char* text = source.data();
        const int length = static_cast<int>(source.size());
        glslang::TShader shader(language);
        shader.setStringsWithLengths(&text, &length, 1);
        setEnvironment(shader, language, target);
        const EShMessages messages = static_cast<EShMessages>(EShMsgSpvRules | EShMsgVulkanRules);
        glslang::TShader::ForbidIncluder includer;
        std::string output;
        if (!shader.preprocess(GetDefaultResources(), 450, ENoProfile, false, false, messages, &output, includer))
            return std::nullopt;
        // Line markers and blank lines never reach the SPIR-V.
        std::string tokens;
        tokens.reserve(output.size());
        for (std::string_view rest = output; !rest.empty();)
        {
            const std::string_view line = rest.substr(0, rest.find('\n'));
            rest.remove_prefix(std::min(line.size() + 1, rest.size()));
            const std::size_t first = line.find_first_not_of(" \t");
            if (first == std::string_view::npos || line.substr(first).starts_with("#line"))
                continue;
            tokens += line;
            tokens += '\n';
        }
        return tokens;
    }

    SpirvLinked SpirvCompiler::compileLinked(
        SpirvTarget target, std::string_view vertex, std::string_view fragment, std::string_view name) const
    {
        const std::string shaderName(name);
        const char* names = shaderName.c_str();
        const EShMessages messages = static_cast<EShMessages>(EShMsgSpvRules | EShMsgVulkanRules);
        SpirvLinked result;

        const auto prepare = [&](glslang::TShader& shader, EShLanguage language, std::string_view source) {
            const char* text = source.data();
            const int length = static_cast<int>(source.size());
            shader.setStringsWithLengthsAndNames(&text, &length, &names, 1);
            setEnvironment(shader, language, target);
            shader.setAutoMapBindings(false);
            shader.setAutoMapLocations(true);
            if (shader.parse(GetDefaultResources(), 450, false, messages))
                return true;
            append(result.mError, shader.getInfoLog());
            append(result.mError, "ERROR: the stage did not compile");
            return false;
        };

        glslang::TShader vertexShader(EShLangVertex);
        glslang::TShader fragmentShader(EShLangFragment);
        if (!prepare(vertexShader, EShLangVertex, vertex) || !prepare(fragmentShader, EShLangFragment, fragment))
            return result;

        glslang::TProgram program;
        program.addShader(&vertexShader);
        program.addShader(&fragmentShader);
        // The GLSL mapper pairs outputs with inputs by name.
        const std::unique_ptr<glslang::TIoMapper> mapper(glslang::GetGlslIoMapper());
        const bool linked = program.link(messages);
        const std::unique_ptr<glslang::TIoMapResolver> resolver(
            linked ? program.getGlslIoResolver(EShLangVertex) : nullptr);
        if (!linked || !program.mapIO(resolver.get(), mapper.get()))
        {
            append(result.mError, program.getInfoLog());
            append(result.mError, "ERROR: the stages did not link");
            return result;
        }

        for (const auto& [language, code] :
            { std::pair(EShLangVertex, &result.mVertex), std::pair(EShLangFragment, &result.mFragment) })
        {
            glslang::SpvOptions options;
            options.validate = true;
            options.disableOptimizer = false;
            options.optimizeSize = true;
            spv::SpvBuildLogger logger;
            glslang::GlslangToSpv(*program.getIntermediate(language), *code, &logger, &options);
            const std::string logged = logger.getAllMessages();
            if (code->empty() || reportsSpirvError(logged))
            {
                append(result.mError, logged.c_str());
                append(result.mError, "ERROR: no valid SPIR-V");
                result.mVertex.clear();
                result.mFragment.clear();
                return result;
            }
        }
        return result;
    }

    bool reportsSpirvError(std::string_view log)
    {
        constexpr std::string_view error = "error: ";
        return log.starts_with(error) || log.find("\nerror: ") != std::string_view::npos;
    }

    std::string getSpirvCompilerVersion()
    {
        const glslang::Version version = glslang::GetVersion();
        const char* flavor = version.flavor == nullptr ? "" : version.flavor;
        // Bump the options when compile() changes what it emits.
        return std::format("glslang {}.{}.{}{} options 5", version.major, version.minor, version.patch, flavor);
    }
}
