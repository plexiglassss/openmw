#ifndef OPENMW_COMPONENTS_SHADERMANAGER_H
#define OPENMW_COMPONENTS_SHADERMANAGER_H

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <vector>

#include <osg/Program>
#include <osg/Shader>
#include <osg/ref_ptr>

#include "materialmode.hpp"

#ifdef OPENMW_USE_VULKAN
#include "spirvcache.hpp"
#endif

namespace osgViewer
{
    class Viewer;
}

namespace Shader
{
    struct HotReloadManager;

    // What a program's templates implement.
    enum class ProgramCapability : unsigned int
    {
        None = 0,
        Instanced = 1 << 0,
        ArrayMaterial = 1 << 1,
        UberMaterial = 1 << 2,
    };

    constexpr ProgramCapability operator|(ProgramCapability lhs, ProgramCapability rhs)
    {
        return static_cast<ProgramCapability>(static_cast<unsigned int>(lhs) | static_cast<unsigned int>(rhs));
    }

    constexpr bool hasCapability(ProgramCapability set, ProgramCapability flag)
    {
        return (static_cast<unsigned int>(set) & static_cast<unsigned int>(flag)) != 0;
    }

#ifdef OPENMW_USE_VULKAN
    /// One instanced twin compiled for a device.
    struct SpirvProgram
    {
        std::string mTemplate;
        std::vector<std::uint32_t> mVertex;
        std::vector<std::uint32_t> mFragment;
        std::map<std::string, std::string> mDefines;
        std::uint64_t mVertexHash = 0;
        std::uint64_t mFragmentHash = 0;
        /// Fragment SPIR-V cache key; equal keys mean equal code.
        std::uint64_t mFragmentCode = 0;
        std::uint32_t mFragmentConstants = ~0u;
        SpirvTarget mTarget = SpirvTarget::Vulkan14;
        std::int64_t mMicroseconds = 0;
        /// True when both stages came from cache.
        bool mCacheHit = false;
        std::string mLog;
    };

    /// Drops GLSL comments, keeping every line.
    std::string stripComments(std::string_view source);
#endif

    /// @brief Reads shader template files and turns them into a concrete shader, based on a list of define's.
    /// @par Shader templates can get the value of a define with the syntax @define.
    class ShaderManager
    {
    public:
        friend HotReloadManager;
        ShaderManager();
        ~ShaderManager();

        void setShaderPath(const std::filesystem::path& path);

        typedef std::map<std::string, std::string> DefineMap;

        /// Create or retrieve a shader instance.
        /// @param templateName The path of the shader template.
        /// @param defines Define values that can be retrieved by the shader template.
        /// @param shaderType The type of shader (usually vertex or fragment shader).
        /// @note May return nullptr on failure.
        /// @note Thread safe, use getShaderInternal within the ShaderManager if you've already locked the mutex.
        osg::ref_ptr<osg::Shader> getShader(std::string templateName, const DefineMap& defines = {},
            std::optional<osg::Shader::Type> type = std::nullopt);

        /// Joins the linked modules into one source.
        std::optional<std::string> getUnifiedSource(
            const std::string& templateName, const DefineMap& defines, osg::Shader::Type stage);

        typedef std::map<std::string, int> SamplerBindingMap;

        /// @param samplers Sampler uniforms to bind once per linked program instead of on every stateset.
        /// @param capabilities What the templates implement for getInstancedProgram.
        osg::ref_ptr<osg::Program> getProgram(const std::string& templateName, const DefineMap& defines = {},
            const osg::Program* programTemplate = nullptr, const SamplerBindingMap& samplers = {},
            ProgramCapability capabilities = ProgramCapability::None);

        osg::ref_ptr<osg::Program> getProgram(osg::ref_ptr<osg::Shader> vertexShader,
            osg::ref_ptr<osg::Shader> fragmentShader, const osg::Program* programTemplate = nullptr,
            const SamplerBindingMap& samplers = {}, ProgramCapability capabilities = ProgramCapability::None);

        static constexpr unsigned int sInstanceSlotAttribute = 6;

        /// Compiles a GPU-instanced material variant.
        /// @note Returns nullptr when the program lacks the capabilities the mode needs.
        /// @param uber Whether materials may read every UV set from the first.
        osg::ref_ptr<osg::Program> getInstancedProgram(
            const osg::Program& program, MaterialMode mode, bool full = false, bool uber = true);

        /// Defines that select the instance and material bodies.
        static void applyInstancedDefines(DefineMap& defines, MaterialMode mode);

#ifdef OPENMW_USE_VULKAN
        using SpirvRequest
            = std::tuple<std::string, DefineMap, ProgramCapability, MaterialMode, SpirvTarget, bool, bool>;
        using SpirvPrograms = std::map<SpirvRequest, std::shared_ptr<const SpirvProgram>>;

        struct ProgramSource
        {
            std::string mTemplate;
            DefineMap mDefines;
            ProgramCapability mCapabilities = ProgramCapability::None;
        };

        std::optional<ProgramSource> describeProgram(const osg::Program& program);

        std::optional<SpirvRequest> describeSpirv(const osg::Program& program, MaterialMode mode, SpirvTarget target,
            bool full = false, bool depthOnly = false, const DefineMap& stateDefines = {});

        /// Waits for pending twins; excludes failed requests.
        SpirvPrograms spirvPrograms();

        /// The instanced twin as SPIR-V, memoised.
        /// @note Null when a stage fails to compile.
        std::shared_ptr<const SpirvProgram> getSpirvProgram(const SpirvRequest& request);

        /// Finds ready twins; source aliases never compile.
        std::shared_ptr<const SpirvProgram> findSpirvProgram(const SpirvRequest& request);

        /// Defines of a program's depth prepass twin.
        static void applyDepthDefines(DefineMap& defines);

        /// Object coordinates packed beside the material flags.
        static std::optional<std::uint32_t> objectUvMask(std::string_view name, const DefineMap& defines);

        /// True when a program reads UV sets 1-6.
        static bool readsUvSets(const DefineMap& defines);

        /// Defines a program's SPIR-V twin compiles with.
        static DefineMap spirvTwinDefines(
            DefineMap defines, ProgramCapability capabilities, MaterialMode mode, bool full, bool uberMaterial);

        /// Compiled SPIR-V lives here between sessions.
        void setSpirvCache(const std::filesystem::path& cachePath);

        /// @note Logs and returns nullopt on failure.
        std::optional<std::vector<std::uint32_t>> compileSpirv(
            SpirvStage stage, SpirvTarget target, std::string_view source, std::string_view name);

        /// Links two stages without holding the twin lock.
        SpirvLinked compileLinkedSpirv(
            SpirvTarget target, std::string_view vertex, std::string_view fragment, std::string_view name);

        /// One template stage's unified source as SPIR-V.
        std::optional<std::vector<std::uint32_t>> compileTemplate(
            const std::string& templateName, const DefineMap& defines, SpirvStage stage, SpirvTarget target);

        /// A vertex and fragment pair; null when either fails.
        std::unique_ptr<SpirvProgram> compileFixedProgram(
            const std::string& vertex, const std::string& fragment, SpirvTarget target, const DefineMap& defines = {});

        /// The twin of a linked program.
        /// @param depthOnly Compiles the position-only arm.
        /// @param stateDefines Override the program's; imported ones become lines.
        std::shared_ptr<const SpirvProgram> getSpirvProgram(const osg::Program& program, MaterialMode mode,
            SpirvTarget target, bool full = false, bool depthOnly = false, const DefineMap& stateDefines = {});

        /// A twin stage's source without comments; nullopt once stale.
        std::optional<std::string> getSpirvSource(const SpirvProgram& program, SpirvStage stage);

        /// Counts global define changes; held twins are stale after one.
        std::uint64_t getDefineGeneration() const
        {
            return mDefineGeneration.load(std::memory_order_acquire);
        }

        /// Whether a twin's sources changed after the generation.
        bool twinChanged(const SpirvProgram& program, std::uint64_t generation);
#endif

        std::optional<int> getSamplerUnit(const osg::Program& program, std::string_view name) const;

        const osg::Program* getProgramTemplate() const
        {
            return mProgramTemplate;
        }
        void setProgramTemplate(const osg::Program* program)
        {
            if (mProgramTemplate != program)
                ++mCompileRevision;
            mProgramTemplate = program;
        }

        // In-place shader changes invalidate completed scene compile receipts.
        std::uint64_t compileRevision() const { return mCompileRevision.load(); }

        /// Clone an osg::Program including bindUniformBlocks that osg::Program::clone does not copy for some reason.
        static osg::ref_ptr<osg::Program> cloneProgram(const osg::Program*);

        /// Get (a copy of) the DefineMap used to construct all shaders
        DefineMap getGlobalDefines();

        /// Set the DefineMap used to construct all shaders
        /// @param defines The DefineMap to use
        /// @note This will change the source code for any shaders already created, potentially causing problems if
        /// they're being used to render a frame. It is recommended that any associated Viewers have their threading
        /// stopped while this function is running if any shaders are in use.
        void setGlobalDefines(DefineMap& globalDefines);

        void releaseGLObjects(osg::State* state);

        bool createSourceFromTemplate(std::string& source, std::vector<std::string>& linkedShaderTemplateNames,
            const std::string& templateName, const ShaderManager::DefineMap& defines);

        void setMaxTextureUnits(int maxTextureUnits)
        {
            mMaxTextureUnits = maxTextureUnits;
        }
        int getMaxTextureUnits() const
        {
            return mMaxTextureUnits;
        }
        int getAvailableTextureUnits() const
        {
            return mMaxTextureUnits - mReservedTextureUnits;
        }

        enum class Slot
        {
            OpaqueDepthTexture,
            OpaqueColorTexture,
            SkyTexture,
            ShadowMaps,
            SLOT_COUNT
        };

        int reserveGlobalTextureUnits(Slot slot, int count = 1);

        void update(osgViewer::Viewer& viewer, const std::function<void()>& beforeReload = {});
        void setHotReloadEnabled(bool value);
        void triggerShaderReload();

    private:
        struct BuiltSources;

        /// Expands missing sources with the lock released.
        BuiltSources buildSources(
            std::unique_lock<std::mutex>& lock, const std::string& templateName, const DefineMap& defines);
        /// Whether the shader exists with current sources.
        bool isCurrent(const std::string& name, const DefineMap& defines) const;
        osg::ref_ptr<osg::Shader> getShaderInternal(std::string templateName, const DefineMap& defines = {},
            std::optional<osg::Shader::Type> type = std::nullopt, BuiltSources* built = nullptr);
        osg::ref_ptr<osg::Program> getProgramInternal(const osg::ref_ptr<osg::Shader>& vertexShader,
            const osg::ref_ptr<osg::Shader>& fragmentShader, const osg::Program* programTemplate,
            const SamplerBindingMap& samplers, ProgramCapability capabilities);
        void getLinkedShaders(const osg::ref_ptr<osg::Shader>& shader,
            const std::vector<std::string>& linkedShaderNames, const DefineMap& defines, BuiltSources* built = nullptr);
#ifdef OPENMW_USE_VULKAN
        std::shared_ptr<const SpirvProgram> compileTwin(const std::string& templateName, const DefineMap& defines,
            ProgramCapability capabilities, MaterialMode mode, SpirvTarget target, bool full, bool uber);
        std::optional<std::string> residentSource(const std::string& name, const DefineMap& defines);
        /// The twin lock, taken once no twin compiles.
        std::unique_lock<std::mutex> lockIdleTwins();
        /// Global define names a template's text reads.
        const std::set<std::string, std::less<>>& templateReads(const std::string& name);
        bool changedSince(const SpirvProgram& program, std::uint64_t generation) const;
        /// Ends one stage compile; waiting threads load it.
        struct StageRelease;
#endif
        void addLinkedShaders(osg::ref_ptr<osg::Shader> shader, osg::ref_ptr<osg::Program> program);

        std::filesystem::path mPath;

        DefineMap mGlobalDefines;

        // <name, code>
        typedef std::map<std::string, std::string> TemplateMap;
        TemplateMap mShaderTemplates;

        typedef std::pair<std::string, DefineMap> MapKey;
        /// Lookups borrow the name and defines.
        struct MapKeyLess
        {
            using is_transparent = void;
            template <class Left, class Right>
            bool operator()(const Left& left, const Right& right) const
            {
                return std::tie(left.first, left.second) < std::tie(right.first, right.second);
            }
        };
        typedef std::map<MapKey, osg::ref_ptr<osg::Shader>, MapKeyLess> ShaderMap;
        ShaderMap mShaders;
        /// Shader entries by key hash; map nodes never move.
        std::unordered_multimap<std::size_t, ShaderMap::iterator> mShaderHashes;

        static std::size_t hashShaderKey(std::string_view templateName, const DefineMap& defines);

        typedef std::multimap<std::pair<osg::ref_ptr<osg::Shader>, osg::ref_ptr<osg::Shader>>,
            osg::ref_ptr<osg::Program>>
            ProgramMap;
        ProgramMap mPrograms;

        /// Cached shader keys live until the manager is destroyed.
        std::map<const osg::Shader*, const MapKey*> mShaderKeys;
        std::map<std::tuple<osg::ref_ptr<const osg::Program>, MaterialMode, bool, bool>, osg::ref_ptr<osg::Program>>
            mInstancedPrograms;

#ifdef OPENMW_USE_VULKAN
        friend struct ShaderManagerFixture;
        std::mutex mSpirvMutex;
        std::unique_ptr<SpirvCompiler> mSpirvCompiler;
        std::unique_ptr<SpirvCache> mSpirvCache;
        SpirvPrograms mSpirvPrograms;
        std::map<std::tuple<std::string, SpirvTarget, DefineMap>, std::shared_ptr<const SpirvProgram>> mSpirvAliases;
        /// Twins compiling outside the lock; equal requests wait.
        std::set<SpirvRequest> mSpirvBuilding;
        std::set<std::uint64_t> mSpirvStages;
        std::condition_variable mSpirvBuilt;
        std::atomic<std::uint64_t> mDefineGeneration{ 0 };
        /// Sources older than the global defines; Vulkan regenerates on use.
        std::set<const osg::Shader*> mStaleShaders;
        std::map<std::string, std::set<std::string, std::less<>>, std::less<>> mTemplateReads;
        /// The define generation each shader's source last changed.
        std::unordered_map<const osg::Shader*, std::uint64_t> mChangedAt;
        /// Every source counts as changed at this generation.
        std::uint64_t mAllChangedAt = 0;
#endif

        typedef std::vector<osg::ref_ptr<osg::Shader>> ShaderList;
        typedef std::map<osg::ref_ptr<osg::Shader>, ShaderList> LinkedShadersMap;
        LinkedShadersMap mLinkedShaders;

        std::mutex mMutex;
        std::atomic_uint64_t mCompileRevision{ 0 };
        /// Counts template and global define changes.
        std::uint64_t mSourceGeneration = 0;

        osg::ref_ptr<const osg::Program> mProgramTemplate;

        int mMaxTextureUnits = 0;
        int mReservedTextureUnits = 0;
        std::unique_ptr<HotReloadManager> mHotReloadManager;
        struct ReservedTextureUnits
        {
            int index = -1;
            int count = 0;
        };
        std::array<ReservedTextureUnits, static_cast<int>(Slot::SLOT_COUNT)> mReservedTextureUnitsBySlot = {};
    };

    bool parseForeachDirective(std::string& source, const std::string& templateName, size_t foundPos);
    bool parseLinkDirective(
        std::string& source, std::string& linkTarget, const std::string& templateName, size_t foundPos);

    bool parseDefines(std::string& source, const ShaderManager::DefineMap& defines,
        const ShaderManager::DefineMap& globalDefines, const std::string& templateName);

    bool parseDirectives(std::string& source, std::vector<std::string>& linkedShaderTemplateNames,
        const ShaderManager::DefineMap& defines, const ShaderManager::DefineMap& globalDefines,
        const std::string& templateName);

    ShaderManager::DefineMap getDefaultDefines();

    /// Only the OpenGL entry reads classic falloff.
    std::string classicFalloffDefine();

    /// Each classic group drops its hard-coded Vulkan touches.
    void setClassicDefines(ShaderManager::DefineMap& defines);

    /// Lighting defines the shading settings decide.
    void setShadingDefines(ShaderManager::DefineMap& defines);

    /// Fog, sky and water defines from one effective weather.
    void setWeatherDefines(ShaderManager::DefineMap& defines);

    /// The haze meets the rendered sky.
    bool skyBlendingEnabled();
}

#endif
