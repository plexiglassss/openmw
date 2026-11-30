#include "pass.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <format>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include <osg/BindImageTexture>
#include <osg/FrameBufferObject>
#include <osg/Program>
#include <osg/Shader>
#include <osg/State>
#include <osg/StateSet>

#include <components/resource/scenemanager.hpp>
#include <components/sceneutil/lightmanager.hpp>
#include <components/settings/values.hpp>
#include <components/stereo/multiview.hpp>
#include <components/version/version.hpp>

#include "dialect.hpp"
#include "stateupdater.hpp"
#include "technique.hpp"

namespace
{
    constexpr char s_DefaultVertex[] = R"GLSL(
#if OMW_USE_BINDINGS
    omw_In vec2 omw_Vertex;
#endif
omw_Out vec2 omw_TexCoord;

void main()
{
    omw_Position = vec4(omw_Vertex.xy, 0.0, 1.0);
    omw_TexCoord = omw_Position.xy * 0.5 + 0.5;
})GLSL";

    constexpr char s_DefaultVertexMultiview[] = R"GLSL(
layout(num_views = 2) in;
#if OMW_USE_BINDINGS
    omw_In vec2 omw_Vertex;
#endif
omw_Out vec2 omw_TexCoord;

void main()
{
    omw_Position = vec4(omw_Vertex.xy, 0.0, 1.0);
    omw_TexCoord = omw_Position.xy * 0.5 + 0.5;
})GLSL";

    constexpr char sPassHeader[] = R"GLSL(
#version @version @profile
@extensions

@uboStruct

#define OMW_API_VERSION @apiVersion
#define OMW_REVERSE_Z @reverseZ
#define OMW_RADIAL_FOG @radialFog
#define OMW_EXPONENTIAL_FOG @exponentialFog
#define OMW_HDR @hdr
#define OMW_NORMALS @normals
#define OMW_USE_BINDINGS @useBindings
#define OMW_MULTIVIEW @multiview
#define omw_In @in
#define omw_Out @out
#define omw_Position @position
#define omw_Texture1D @texture1D
#define omw_Texture2D @texture2D
#define omw_Texture2DArray @texture2DArray
#define omw_Texture3D @texture3D
#define omw_Vertex @vertex
#define omw_FragColor @fragColor

@fragBinding

uniform @builtinSampler omw_SamplerLastShader;
uniform @builtinSampler omw_SamplerLastPass;
uniform @builtinSampler omw_SamplerDepth;
uniform @builtinSampler omw_SamplerNormals;
uniform @builtinSampler omw_SamplerDistortion;

uniform vec4 omw_PointLights[@pointLightCount];
uniform int omw_PointLightsCount;

#if OMW_MULTIVIEW
uniform mat4 projectionMatrixMultiView[2];
uniform mat4 invProjectionMatrixMultiView[2];
#endif

int omw_GetPointLightCount()
{
    return omw_PointLightsCount;
}

vec3 omw_GetPointLightWorldPos(int index)
{
    return omw_PointLights[(index * 3)].xyz;
}

vec3 omw_GetPointLightDiffuse(int index)
{
    return omw_PointLights[(index * 3) + 1].xyz;
}

vec3 omw_GetPointLightAttenuation(int index)
{
    return omw_PointLights[(index * 3) + 2].xyz;
}

float omw_GetPointLightRadius(int index)
{
    return omw_PointLights[(index * 3) + 2].w;
}

#if @ubo
    layout(std140) uniform _data { _omw_data omw; };
#else
    uniform _omw_data omw;
#endif


mat4 omw_ProjectionMatrix()
{
#if OMW_MULTIVIEW
    return projectionMatrixMultiView[gl_ViewID_OVR];
#else
    return omw.projectionMatrix;
#endif
}

mat4 omw_InvProjectionMatrix()
{
#if OMW_MULTIVIEW
    return invProjectionMatrixMultiView[gl_ViewID_OVR];
#else
    return omw.invProjectionMatrix;
#endif
}

    float omw_GetDepth(vec2 uv)
    {
#if OMW_MULTIVIEW
        float depth = omw_Texture2DArray(omw_SamplerDepth, vec3(uv, gl_ViewID_OVR)).r;
#else
        float depth = omw_Texture2D(omw_SamplerDepth, uv).r;
#endif
#if OMW_REVERSE_Z
        return 1.0 - depth;
#else
        return depth;
#endif
    }

    vec4 omw_GetDistortion(vec2 uv)
    {
#if OMW_MULTIVIEW
        return omw_Texture2DArray(omw_SamplerDistortion, vec3(uv, gl_ViewID_OVR));
#else
        return omw_Texture2D(omw_SamplerDistortion, uv);
#endif
    }

    vec4 omw_GetLastShader(vec2 uv)
    {
#if OMW_MULTIVIEW
        return omw_Texture2DArray(omw_SamplerLastShader, vec3(uv, gl_ViewID_OVR));
#else
        return omw_Texture2D(omw_SamplerLastShader, uv);
#endif
    }

    vec4 omw_GetLastPass(vec2 uv)
    {
#if OMW_MULTIVIEW
        return omw_Texture2DArray(omw_SamplerLastPass, vec3(uv, gl_ViewID_OVR));
#else
        return omw_Texture2D(omw_SamplerLastPass, uv);
#endif
    }

    vec3 omw_GetNormals(vec2 uv)
    {
#if OMW_MULTIVIEW
        return omw_Texture2DArray(omw_SamplerNormals, vec3(uv, gl_ViewID_OVR)).rgb * 2.0 - 1.0;
#else
        return omw_Texture2D(omw_SamplerNormals, uv).rgb * 2.0 - 1.0;
#endif
    }

    vec3 omw_GetNormalsWorldSpace(vec2 uv)
    {
        return (vec4(omw_GetNormals(uv), 0.0) * omw.viewMatrix).rgb;
    }

    vec3 omw_GetWorldPosFromUV(vec2 uv)
    {
        float depth = omw_GetDepth(uv);
#if (OMW_REVERSE_Z == 1)
        float flippedDepth = 1.0 - depth;
#else
        float flippedDepth = depth * 2.0 - 1.0;
#endif
        vec4 clip_space = vec4(uv * 2.0 - 1.0, flippedDepth, 1.0);
        vec4 world_space = omw.invViewMatrix * (omw.invProjectionMatrix * clip_space);
        return world_space.xyz / world_space.w;
    }

    float omw_GetLinearDepth(vec2 uv)
    {
#if (OMW_REVERSE_Z == 1)
        float depth = omw_GetDepth(uv);
        float dist = omw.near * omw.far / (omw.far + depth * (omw.near - omw.far));
#else
        float depth = omw_GetDepth(uv) * 2.0 - 1.0;
        float dist = 2.0 * omw.near * omw.far / (omw.far + omw.near - depth * (omw.far - omw.near));
#endif

        return dist;
    }

float omw_EstimateFogCoverageFromUV(vec2 uv)
    {
#if OMW_RADIAL_FOG
        vec3 uvPos = omw_GetWorldPosFromUV(uv);
        float dist = length(uvPos - omw.eyePos.xyz);
#else
        float dist = omw_GetLinearDepth(uv);
#endif
#if OMW_EXPONENTIAL_FOG
        float fogValue = 1.0 - exp(-2.0 * max(0.0, dist - omw.fogNear/2.0) / (omw.fogFar - omw.fogNear/2.0));
#else
        float fogValue = clamp((dist - omw.fogNear) / (omw.fogFar - omw.fogNear), 0.0, 1.0);
#endif

        return fogValue;
    }

#if OMW_HDR
    uniform sampler2D omw_EyeAdaptation;
#endif

    float omw_GetEyeAdaptation()
    {
#if OMW_HDR
        return omw_Texture2D(omw_EyeAdaptation, vec2(0.5, 0.5)).r;
#else
        return 1.0;
#endif
    }
)GLSL";

    // Spellings older techniques use.
    constexpr char sLegacySpellings[] = R"GLSL(
#define texture1D texture
#define texture2D texture
#define texture3D texture
#define texture2DArray texture
#define texture2DLod textureLod
#define texture2DProj textureProj
)GLSL";

    /// Opt-in: these overloads hide the converting built-in ones.
    constexpr char sBoolMix[] = R"GLSL(
#ifdef OMW_BOOL_MIX
vec2 mix(vec2 x, vec2 y, bool a) { return a ? y : x; }
vec3 mix(vec3 x, vec3 y, bool a) { return a ? y : x; }
vec4 mix(vec4 x, vec4 y, bool a) { return a ? y : x; }
#endif
)GLSL";

    constexpr char sVulkanVertex[] = R"GLSL(
#define varying out
#define attribute in
#define gl_Vertex omw_Vertex

vec4 _omw_FullscreenVertex()
{
    return vec4(float((gl_VertexIndex & 1) << 2) - 1.0, float((gl_VertexIndex & 2) << 1) - 1.0, 0.0, 1.0);
}
)GLSL";

    constexpr char sVulkanFragment[] = R"GLSL(
layout(location = 0) out vec4 omw_FragColor;
#define gl_FragColor omw_FragColor
#define varying in
)GLSL";

    using Defines = std::vector<std::pair<std::string, std::string>>;

    std::string substitute(std::string header, const Defines& defines)
    {
        for (const auto& [define, value] : defines)
            for (size_t pos = header.find(define); pos != std::string::npos; pos = header.find(define))
                header.replace(pos, define.size(), value);
        return header;
    }

    std::string extensionBlock(const Fx::Technique& technique)
    {
        std::stringstream extBlock;
        for (const auto& extension : technique.getGLSLExtensions())
            extBlock << "#ifdef " << extension << '\n'
                     << "\t#extension " << extension << ": enable" << '\n'
                     << "#endif" << '\n';
        return extBlock.str();
    }

    std::string binding(std::uint32_t slot)
    {
        return std::format("layout(set = 0, binding = {}) ", slot);
    }

    /// Prefixes a declaration the template makes.
    void bindUniform(std::string& header, std::string_view declaration, std::string_view layout)
    {
        const std::size_t at = header.find(declaration);
        if (at == std::string::npos)
            throw std::logic_error(std::format("The pass header lacks '{}'", declaration));
        header.insert(at, layout);
    }
}

namespace Fx
{
    Pass::Pass(Pass::Type type, Pass::Order order, bool ubo)
        : mCompiled(false)
        , mType(type)
        , mOrder(order)
        , mLegacyGLSL(true)
        , mUBO(ubo)
    {
    }

    std::string Pass::getPassHeader(Technique& technique, std::string_view preamble, bool fragOut)
    {
        const Defines defines
            = { { "@pointLightCount", std::to_string(SceneUtil::PPLightBuffer::sMaxPPLightsArraySize) },
                  { "@apiVersion", std::to_string(Version::getPostprocessingApiRevision()) },
                  { "@version", std::to_string(technique.getGLSLVersion()) },
                  { "@multiview", Stereo::getMultiview() ? "1" : "0" },
                  { "@builtinSampler", Stereo::getMultiview() ? "sampler2DArray" : "sampler2D" },
                  { "@profile", technique.getGLSLProfile() }, { "@extensions", extensionBlock(technique) },
                  { "@uboStruct", StateUpdater::getStructDefinition() }, { "@ubo", mUBO ? "1" : "0" },
                  { "@normals", technique.getNormals() ? "1" : "0" },
                  { "@reverseZ", SceneUtil::AutoDepth::isReversed() ? "1" : "0" },
                  { "@radialFog", Settings::fog().mRadialFog ? "1" : "0" },
                  { "@exponentialFog", Settings::fog().mExponentialFog ? "1" : "0" },
                  { "@hdr", technique.getHDR() ? "1" : "0" }, { "@in", mLegacyGLSL ? "varying" : "in" },
                  { "@out", mLegacyGLSL ? "varying" : "out" }, { "@position", "gl_Position" },
                  { "@texture1D", mLegacyGLSL ? "texture1D" : "texture" },
                  // Note, @texture2DArray must be defined before @texture2D since @texture2D is a perfect prefix of
                  // texture2DArray
                  { "@texture2DArray", mLegacyGLSL ? "texture2DArray" : "texture" },
                  { "@texture2D", mLegacyGLSL ? "texture2D" : "texture" },
                  { "@texture3D", mLegacyGLSL ? "texture3D" : "texture" },
                  { "@vertex", mLegacyGLSL ? "gl_Vertex" : "_omw_Vertex" },
                  { "@fragColor", mLegacyGLSL ? "gl_FragColor" : "_omw_FragColor" },
                  { "@useBindings", mLegacyGLSL ? "0" : "1" },
                  { "@fragBinding", mLegacyGLSL ? "" : "out vec4 omw_FragColor;" } };

        std::string header = substitute(sPassHeader, defines);

        for (const auto& target : mRenderTargets)
            header.append("uniform sampler2D " + target + ";");

        for (auto& uniform : technique.getUniformMap())
            if (auto glsl = uniform->getGLSL())
                header.append(glsl.value());

        header.append(preamble);

        return header;
    }

    std::string Pass::getVulkanSource(Technique& technique, osg::Shader::Type stage) const
    {
        const bool vertex = stage == osg::Shader::VERTEX;
        const int version = std::max(technique.getGLSLVersion(), 330);
        std::string extensions = extensionBlock(technique);
        // Explicit bindings need 4.20 or this.
        if (version < 420)
            extensions += "#extension GL_ARB_shading_language_420pack : require\n";
        const std::string lights = std::to_string(SceneUtil::PPLightBuffer::sMaxPPLightsArraySize);
        const Defines defines = { { "@pointLightCount", lights },
            { "@apiVersion", std::to_string(Version::getPostprocessingApiRevision()) },
            { "@version", std::to_string(version) }, { "@multiview", "0" }, { "@builtinSampler", "sampler2D" },
            { "@profile", "" }, { "@extensions", extensions }, { "@uboStruct", StateUpdater::getStructDefinition() },
            { "@ubo", "1" }, { "@normals", technique.getNormals() ? "1" : "0" }, { "@reverseZ", "1" },
            { "@radialFog", Settings::fog().mRadialFog ? "1" : "0" },
            { "@exponentialFog", Settings::fog().mExponentialFog ? "1" : "0" },
            { "@hdr", technique.getHDR() ? "1" : "0" }, { "@in", "in" }, { "@out", "out" },
            { "@position", "gl_Position" }, { "@texture1D", "texture" }, { "@texture2DArray", "texture" },
            { "@texture2D", "texture" }, { "@texture3D", "texture" }, { "@vertex", "_omw_FullscreenVertex()" },
            { "@fragColor", "_omw_FragColor" }, { "@useBindings", "0" },
            { "@fragBinding", std::string(vertex ? sVulkanVertex : sVulkanFragment) + sLegacySpellings + sBoolMix } };

        std::string header = substitute(sPassHeader, defines);
        bindUniform(header, "uniform sampler2D omw_SamplerLastShader;", binding(VulkanBinding::sLastShader));
        bindUniform(header, "uniform sampler2D omw_SamplerLastPass;", binding(VulkanBinding::sLastPass));
        bindUniform(header, "uniform sampler2D omw_SamplerDepth;", binding(VulkanBinding::sDepth));
        bindUniform(header, "uniform sampler2D omw_SamplerNormals;", binding(VulkanBinding::sNormals));
        bindUniform(header, "uniform sampler2D omw_SamplerDistortion;", binding(VulkanBinding::sDistortion));
        bindUniform(header, "uniform sampler2D omw_EyeAdaptation;", binding(VulkanBinding::sEyeAdaptation));
        bindUniform(header, "uniform _data", binding(VulkanBinding::sData));
        const std::string pointLights
            = "uniform vec4 omw_PointLights[" + lights + "];\nuniform int omw_PointLightsCount;";
        const std::size_t at = header.find(pointLights);
        if (at == std::string::npos)
            throw std::logic_error("The pass header lacks its point lights");
        header.replace(at, pointLights.size(),
            std::format("layout(std140, set = 0, binding = {}) uniform _omw_lights\n{{\n    vec4 omw_PointLights[{}];\n"
                        "    int omw_PointLightsCount;\n}};",
                VulkanBinding::sLights, lights));

        std::string block;
        for (const PassSampler& sampler : passSamplers(technique, *this))
        {
            constexpr std::array<std::string_view, 3> types = { "sampler1D", "sampler2D", "sampler3D" };
            header += std::format("{}uniform {} {};\n", binding(sampler.mBinding), types[sampler.mType], sampler.mName);
        }
        for (const auto& uniform : technique.getUniformMap())
        {
            if (uniform->mSamplerType)
                continue;
            if (!uniform->isLoose())
            {
                header += uniform->getGLSL().value_or("");
                continue;
            }
            const std::size_t count = uniform->getNumElements();
            const bool array = std::visit([](auto&& arg) { return arg.isArray(); }, uniform->mData);
            block += std::format("    {} {}{};\n", uniform->getGLSLType(), uniform->mName,
                array ? std::format("[{}]", count) : std::string());
        }
        if (!block.empty())
            header += std::format("\nlayout(std140, set = 0, binding = {}) uniform _omw_uniforms\n{{\n{}}};\n",
                VulkanBinding::sUniforms, block);

        // The engine supplies the descriptor-qualified sampler declarations.
        // Legacy shaders may repeat those same loose declarations themselves.
        // Keep their original OpenGL source and remove only matching repeats
        // from the Vulkan body, leaving conflicts for the compiler to diagnose.
        return header.append(withoutSamplerRedeclarations(
            mPreamble + (vertex ? mVertexSource : mFragmentSource), passSamplers(technique, *this)));
    }

    void Pass::prepareStateSet(osg::StateSet* stateSet, const std::string& name) const
    {
        osg::ref_ptr<osg::Program> program = new osg::Program;
        if (mType == Type::Pixel)
        {
            program->addShader(new osg::Shader(*mVertex));
            program->addShader(new osg::Shader(*mFragment));
        }
        else if (mType == Type::Compute)
        {
            program->addShader(new osg::Shader(*mCompute));
        }

        if (mUBO)
            program->addBindUniformBlock("_data", static_cast<int>(Resource::SceneManager::UBOBinding::PostProcessor));

        program->setName(name);

        if (!mLegacyGLSL)
        {
            program->addBindFragDataLocation("_omw_FragColor", 0);
            program->addBindAttribLocation("_omw_Vertex", 0);
        }

        stateSet->setAttribute(program);

        if (mBlendSource && mBlendDest)
            stateSet->setAttributeAndModes(new osg::BlendFunc(mBlendSource.value(), mBlendDest.value()));

        if (mBlendEq)
            stateSet->setAttributeAndModes(new osg::BlendEquation(mBlendEq.value()));
    }

    void Pass::dirty()
    {
        mVertex = nullptr;
        mFragment = nullptr;
        mCompute = nullptr;
        mCompiled = false;
    }

    void Pass::compile(Technique& technique, std::string_view preamble)
    {
        if (mCompiled)
            return;

        mLegacyGLSL = technique.getGLSLVersion() < 330;

        if (mType == Type::Pixel)
        {
            if (!mVertex)
                mVertex = new osg::Shader(
                    osg::Shader::VERTEX, Stereo::getMultiview() ? s_DefaultVertexMultiview : s_DefaultVertex);

            mPreamble = preamble;
            mVertexSource = mVertex->getShaderSource();
            mFragmentSource = mFragment->getShaderSource();
            mVertex->setShaderSource(getPassHeader(technique, preamble).append(mVertex->getShaderSource()));
            mFragment->setShaderSource(getPassHeader(technique, preamble, true).append(mFragment->getShaderSource()));

            mVertex->setName(mName);
            mFragment->setName(mName);
        }
        else if (mType == Type::Compute)
        {
            mCompute->setShaderSource(getPassHeader(technique, preamble).append(mCompute->getShaderSource()));
            mCompute->setName(mName);
        }

        mCompiled = true;
    }

}
