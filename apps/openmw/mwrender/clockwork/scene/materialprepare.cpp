#include "../../renderingmanager.hpp"

#include "../../../mwbase/environment.hpp"
#include "../../../mwbase/statemanager.hpp"
#include "../../../mwbase/world.hpp"
#include "../../../mwworld/esmstore.hpp"
#include "../../../mwworld/weather.hpp"
#include "../../gpuscene.hpp"
#include "../../gpuscenekeys.hpp"
#include "../../gpuscenematerial.hpp"
#include "../../groundcover.hpp"
#include "../../renderbin.hpp"
#include "../../sky.hpp"
#include "../../water.hpp"
#include "../device/renderer.hpp"
#include "../frame/preparation.hpp"
#include "materialcatalog.hpp"

#include <components/debug/debuglog.hpp>
#include <components/esm3/loadarmo.hpp>
#include <components/esm3/loadbody.hpp>
#include <components/esm3/loadclot.hpp>
#include <components/esm4/loadwrld.hpp>
#include <components/fallback/fallback.hpp>
#include <components/l10n/manager.hpp>
#include <components/loadinglistener/loadinglistener.hpp>
#include <components/misc/pathhelpers.hpp>
#include <components/misc/resourcehelpers.hpp>
#include <components/misc/thread.hpp>
#include <components/nifosg/nifloader.hpp>
#include <components/resource/imagemanager.hpp>
#include <components/resource/niffilemanager.hpp>
#include <components/resource/resourcesystem.hpp>
#include <components/resource/scenemanager.hpp>
#include <components/sceneutil/glextensions.hpp>
#include <components/sceneutil/lightmanager.hpp>
#include <components/sceneutil/stateupdater.hpp>
#include <components/settings/settings.hpp>
#include <components/settings/weather.hpp>
#include <components/stereo/stereomanager.hpp>
#include <components/terrain/world.hpp>
#include <components/toutf8/toutf8.hpp>
#include <components/vfs/manager.hpp>
#include <components/vfs/recursivedirectoryiterator.hpp>

#include <osg/Version>
#include <osgDB/Registry>
#include <osgViewer/Viewer>

#include <SDL_events.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <iomanip>
#include <limits>
#include <locale>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <thread>
#include <tuple>
#include <unordered_map>

namespace MWRender
{
    namespace
    {
        constexpr std::size_t sMaterialBatch = 64;
        constexpr std::size_t sMaterialLimit = 65536;
        constexpr std::uint32_t sNoMaterial = ~0u;
        // Re-offers yield to the loading screen and wait after refusals.
        constexpr std::chrono::milliseconds sSettleTime(50);
        constexpr std::chrono::milliseconds sRetryDelay(100);
        using Request = Shader::ShaderManager::SpirvRequest;
        using Program = std::shared_ptr<const Shader::SpirvProgram>;

        struct ModelReader
        {
            bool mNode = false;
            bool mStream = false;
        };

        std::map<std::string, ModelReader> modelReaders(const VFS::Manager& vfs)
        {
            std::map<std::string, ModelReader> result;
            for (const auto& path : vfs.getRecursiveDirectoryIterator())
                result.try_emplace(std::string(Misc::getFileExtension(path.value())));
            // The scene manager's model types; probing others loads foreign plugins.
            constexpr std::string_view meshTypes[] = { "osg", "osgt", "osgb", "osgx", "osg2", "dae" };
            for (auto& [extension, kind] : result)
            {
                if (extension == "nif")
                    kind = { true, true };
                else if (std::find(std::begin(meshTypes), std::end(meshTypes), extension) != std::end(meshTypes))
                {
                    const auto& list = osgDB::Registry::instance()->getReaderWriterList();
                    const auto found = std::find_if(
                        list.begin(), list.end(), [&](const osg::ref_ptr<osgDB::ReaderWriter>& candidate) {
                            return candidate->acceptsExtension(extension);
                        });
                    if (found == list.end())
                        continue;
                    osgDB::ReaderWriter* reader = found->get();
                    kind.mNode = reader->readNode(std::string(), nullptr).status()
                        != osgDB::ReaderWriter::ReadResult::NOT_IMPLEMENTED;
                    std::istringstream empty;
                    kind.mStream
                        = reader->readNode(empty, nullptr).status() != osgDB::ReaderWriter::ReadResult::NOT_IMPLEMENTED;
                    if (kind.mNode && !kind.mStream)
                        Log(Debug::Warning) << "Model reader lacks stream loading: " << extension;
                }
            }
            return result;
        }

        template <class T>
        void identityField(std::ostream& stream, const T& value)
        {
            stream << value << '\n';
        }

        void identityField(std::ostream& stream, const std::string& value)
        {
            stream << value.size() << ':' << value << '\n';
        }

        std::string materialConfiguration(Shader::MaterialMode mode,
            const std::vector<Clockwork::PassProfile>& profiles, const std::map<std::string, ModelReader>& readers,
            const MWWorld::WeatherStore& weather, const std::vector<VFS::Path::Normalized>& grass, bool esm4)
        {
            std::ostringstream stream;
            stream.imbue(std::locale::classic());
            stream << std::setprecision(std::numeric_limits<double>::max_digits10);
            identityField(stream, 3);
            identityField(stream, static_cast<unsigned>(mode));
            identityField(stream, esm4);
            const auto settings = Clockwork::materialSettings();
            identityField(stream, settings.size());
            for (const auto& [key, value] : settings)
            {
                identityField(stream, key.first);
                identityField(stream, key.second);
                identityField(stream, value);
            }
            const auto fallbacks = [&](const auto& values) {
                identityField(stream, values.size());
                for (const auto& [name, value] : values)
                {
                    identityField(stream, name);
                    identityField(stream, value);
                }
            };
            fallbacks(Fallback::Map::getIntFallbackMap());
            fallbacks(Fallback::Map::getFloatFallbackMap());
            fallbacks(Fallback::Map::getNonNumericFallbackMap());
            identityField(stream, readers.size());
            for (const auto& [extension, kind] : readers)
            {
                identityField(stream, extension);
                identityField(stream, kind.mNode);
                identityField(stream, kind.mStream);
            }
            std::set<std::pair<std::string, std::string>> weatherModels;
            for (const MWWorld::Weather* item : weather)
                weatherModels.emplace(item->mParticleEffect, item->mRainEffect);
            identityField(stream, weatherModels.size());
            for (const auto& [particle, rain] : weatherModels)
            {
                identityField(stream, particle);
                identityField(stream, rain);
            }
            identityField(stream, grass.size());
            for (const auto& path : grass)
                identityField(stream, std::string(path.value()));
            identityField(stream, profiles.size());
            for (const Clockwork::PassProfile& profile : profiles)
            {
                identityField(stream, profile.mColourFormat);
                identityField(stream, profile.mDepthFormat);
                identityField(stream, profile.mNormalsFormat);
                identityField(stream, profile.mShadowFormat);
                identityField(stream, profile.mDistortionFormat);
                identityField(stream, profile.mSamples);
                identityField(stream, profile.mFirstPersonSamples);
                identityField(stream, profile.mPostDepthSamples);
                identityField(stream, profile.mCasting.mOffsetFactor);
                identityField(stream, profile.mCasting.mOffsetUnits);
                identityField(stream, profile.mCasting.mFrontFaceCulling);
                identityField(stream, profile.mCasting.mClamp);
                identityField(stream, profile.mPrepass);
                identityField(stream, profile.mWireframe);
                identityField(stream, profile.mPostDepth);
            }
            return stream.str();
        }

        std::string recipeConfiguration(const Resource::SceneManager& scenes, Shader::MaterialMode mode,
            const ToUTF8::StatelessUtf8Encoder* encoder)
        {
            std::ostringstream stream;
            stream.imbue(std::locale::classic());
            identityField(stream, static_cast<unsigned>(mode));
            identityField(stream, std::string(osgGetVersion()));
            identityField(stream, Resource::getOptimizationOptions());
            identityField(stream, NifOsg::Loader::getShowMarkers());
            identityField(stream, NifOsg::Loader::getSoftEffectEnabled());
            identityField(stream, NifOsg::Loader::getHiddenNodeMask());
            identityField(stream, NifOsg::Loader::getIntersectionDisabledNodeMask());
            identityField(stream, std::getenv("OPENMW_DECOMPRESS_TEXTURES") != nullptr);
            identityField(stream,
                !SceneUtil::glExtensionsReady() || SceneUtil::getGLExtensions().isTextureCompressionS3TCSupported);
            identityField(stream, encoder != nullptr);
            if (encoder != nullptr)
            {
                std::string bytes(128, '\0');
                for (std::size_t i = 0; i < bytes.size(); ++i)
                    bytes[i] = static_cast<char>(i + 128);
                std::string buffer;
                identityField(stream,
                    std::string(encoder->getUtf8(bytes, ToUTF8::BufferAllocationPolicy::FitToRequiredSize, buffer)));
            }
            std::apply([&](const auto&... values) { (identityField(stream, values), ...); }, scenes.shaderSettings());
            identityField(stream, SceneUtil::glExtensionsReady() && SceneUtil::getGLExtensions().isGpuShader4Supported);
            Shader::ShaderManager::DefineMap stereo;
            Stereo::shaderStereoDefines(stereo);
            for (const auto& [name, value] : stereo)
            {
                identityField(stream, name);
                identityField(stream, value);
            }
            return stream.str();
        }

        /// Thrown when a quit request ends preparation.
        struct PreparationStopped
        {
        };

        // Loading input keeps quit events queued; peek for them.
        void stopOnQuit()
        {
            MWBase::StateManager& state = *MWBase::Environment::get().getStateManager();
            SDL_Event event;
            if (!state.hasQuitRequest() && SDL_PeepEvents(&event, 1, SDL_PEEKEVENT, SDL_QUIT, SDL_QUIT) > 0)
                state.requestQuit();
            if (state.hasQuitRequest())
                throw PreparationStopped{};
        }

        struct ModelScan
        {
            std::vector<MaterialRecipe> mRecipes;
            // Material ids of recipes the merge already numbered.
            std::vector<std::uint32_t> mKnown;
            std::map<std::string, Clockwork::MaterialIdentity> mDependencies;
            bool mIndexed = false;
            std::exception_ptr mError;
        };

        /// Scans models on workers; results return in order.
        class ModelScanner
        {
        public:
            using Scan = std::function<ModelScan(std::size_t)>;

            ModelScanner(std::size_t count, std::size_t workers, Scan scan)
                : mScan(std::move(scan))
                , mCount(count)
                , mSlots(workers * 32)
            {
                mWorkers.reserve(workers);
                for (std::size_t i = 0; i < workers; ++i)
                    mWorkers.emplace_back([this] { work(); });
            }

            ~ModelScanner()
            {
                {
                    const std::lock_guard<std::mutex> lock(mMutex);
                    mStop = true;
                }
                mSpace.notify_all();
                for (std::thread& worker : mWorkers)
                    worker.join();
            }

            ModelScanner(const ModelScanner&) = delete;
            ModelScanner& operator=(const ModelScanner&) = delete;

            /// Empty when the wait ends first.
            std::optional<ModelScan> next(std::chrono::milliseconds wait)
            {
                std::unique_lock<std::mutex> lock(mMutex);
                std::optional<ModelScan>& slot = mSlots[mTaken % mSlots.size()];
                if (!mReady.wait_for(lock, wait, [&] { return slot.has_value(); }))
                    return std::nullopt;
                std::optional<ModelScan> result = std::move(slot);
                slot.reset();
                ++mTaken;
                lock.unlock();
                mSpace.notify_all();
                return result;
            }

        private:
            Scan mScan;
            const std::size_t mCount;
            std::vector<std::optional<ModelScan>> mSlots;
            std::vector<std::thread> mWorkers;
            std::mutex mMutex;
            std::condition_variable mReady;
            std::condition_variable mSpace;
            std::size_t mNext = 0;
            std::size_t mTaken = 0;
            bool mStop = false;

            void work()
            {
                std::unique_lock<std::mutex> lock(mMutex);
                while (true)
                {
                    mSpace.wait(lock, [&] { return mStop || mNext >= mCount || mNext < mTaken + mSlots.size(); });
                    if (mStop || mNext >= mCount)
                        return;
                    const std::size_t index = mNext++;
                    lock.unlock();
                    ModelScan result;
                    try
                    {
                        result = mScan(index);
                    }
                    catch (...)
                    {
                        result.mError = std::current_exception();
                    }
                    lock.lock();
                    mSlots[index % mSlots.size()] = std::move(result);
                    if (index == mTaken)
                        mReady.notify_one();
                }
            }
        };

        /// Spare hardware threads, one per two GiB of memory.
        std::size_t scanWorkers(std::size_t threads, std::uint64_t memoryBytes)
        {
            const std::size_t byThreads = threads > 1 ? threads - 1 : 1;
            const std::size_t byMemory
                = memoryBytes == 0 ? byThreads : static_cast<std::size_t>(memoryBytes / (std::uint64_t{ 2 } << 30));
            constexpr std::size_t maxWorkers = 64;
            return std::clamp<std::size_t>(std::min(byThreads, byMemory), 1, maxWorkers);
        }

        /// Orders recipe states as material descriptions do.
        bool stateLess(const osg::StateSet& left, const osg::StateSet& right)
        {
            const int state = left.compare(right, true);
            if (state != 0)
                return state < 0;
            return std::pair{ left.getNestRenderBins(), left.getRenderingHint() }
            < std::pair{ right.getNestRenderBins(), right.getRenderingHint() };
        }

        /// A recipe's identity: program source, flags and state.
        struct MaterialKey
        {
            std::uint32_t mSource = 0;
            bool mActor = false;
            bool mGrass = false;
            bool mSky = false;
            osg::ref_ptr<const osg::StateSet> mState;

            bool operator<(const MaterialKey& other) const
            {
                const auto fields
                    = [](const MaterialKey& key) { return std::tie(key.mSource, key.mActor, key.mGrass, key.mSky); };
                if (fields(*this) != fields(other))
                    return fields(*this) < fields(other);
                return stateLess(*mState, *other.mState);
            }
        };

        /// Numbered materials, published to the scan workers.
        struct KnownMaterials
        {
            std::unordered_map<const osg::Program*, std::uint32_t> mSources;
            std::map<MaterialKey, std::uint32_t> mMaterials;
        };

        /// Moves recipes with a known material to ids.
        void matchKnown(ModelScan& scan, const KnownMaterials& known)
        {
            std::erase_if(scan.mRecipes, [&](const MaterialRecipe& recipe) {
                const auto source = known.mSources.find(recipe.mProgram.get());
                if (source == known.mSources.end())
                    return false;
                const auto found = known.mMaterials.find(
                    MaterialKey{ source->second, recipe.mActor, recipe.mGrass, recipe.mSky, recipe.mState });
                if (found == known.mMaterials.end())
                    return false;
                scan.mKnown.push_back(found->second);
                return true;
            });
        }

        /// Drops recipes equal to an earlier one of the model.
        std::vector<MaterialRecipe> uniqueRecipes(const std::vector<MaterialRecipe>& recipes)
        {
            const auto less = [](const MaterialRecipe* left, const MaterialRecipe* right) {
                if (left->mProgram != right->mProgram)
                    return std::less<const osg::Program*>{}(left->mProgram.get(), right->mProgram.get());
                const auto flags
                    = [](const MaterialRecipe& recipe) { return std::tie(recipe.mActor, recipe.mGrass, recipe.mSky); };
                if (flags(*left) != flags(*right))
                    return flags(*left) < flags(*right);
                return stateLess(*left->mState, *right->mState);
            };
            std::set<const MaterialRecipe*, decltype(less)> seen(less);
            std::vector<MaterialRecipe> result;
            for (const MaterialRecipe& recipe : recipes)
                if (seen.insert(&recipe).second)
                    result.push_back(recipe);
            return result;
        }

        /// Models attach() can hang on a left bone, mirrored.
        std::set<std::string> leftPartModels(const MWWorld::ESMStore& store)
        {
            const MWWorld::Store<ESM::BodyPart>& parts = store.get<ESM::BodyPart>();
            std::set<std::string> result;
            const auto add = [&](const ESM::BodyPart& part) {
                if (!part.mModel.empty())
                    result.emplace(Misc::ResourceHelpers::correctMeshPath(part.mModel.getNormalized()).value());
            };
            // Parts of these kinds hang on both sides.
            for (const ESM::BodyPart& part : parts)
                if (part.mData.mPart >= ESM::BodyPart::MP_Hand && part.mData.mPart <= ESM::BodyPart::MP_Clavicle)
                    add(part);
            const auto referenced = [&](const ESM::PartReferenceList& list) {
                for (const ESM::PartReference& reference : list.mParts)
                {
                    switch (reference.mPart)
                    {
                        case ESM::PRT_LHand:
                        case ESM::PRT_LWrist:
                        case ESM::PRT_LForearm:
                        case ESM::PRT_LUpperarm:
                        case ESM::PRT_LFoot:
                        case ESM::PRT_LAnkle:
                        case ESM::PRT_LKnee:
                        case ESM::PRT_LLeg:
                        case ESM::PRT_LPauldron:
                            break;
                        default:
                            continue;
                    }
                    for (const ESM::RefId& id : { reference.mMale, reference.mFemale })
                    {
                        if (id.empty())
                            continue;
                        // First-person views look for a ".1st" part first.
                        for (const ESM::RefId& candidate :
                            { id, ESM::RefId::stringRefId(id.getRefIdString() + ".1st") })
                            if (const ESM::BodyPart* part = parts.search(candidate))
                                add(*part);
                    }
                }
            };
            for (const ESM::Armor& armor : store.get<ESM::Armor>())
                referenced(armor.mParts);
            for (const ESM::Clothing& clothing : store.get<ESM::Clothing>())
                referenced(clothing.mParts);
            return result;
        }

        bool materialKey(const Clockwork::PipelineKey& key)
        {
            return key.mLayout == VK_NULL_HANDLE && !key.mGuiVertex && !key.mDebugVertex && !key.mDebugShape
                && !key.mStatsQuad && !key.mPostPass;
        }

        bool matchesProgram(const Clockwork::PipelineKey& key, const Program& program)
        {
            return program != nullptr && key.mVertex == program->mVertexHash
                && (key.mFragment == 0 || key.mFragment == program->mFragmentHash);
        }

        Clockwork::MaterialCatalog collectCatalog(const Clockwork::PipelineTable& table, Shader::ShaderManager& shaders)
        {
            Clockwork::MaterialCatalog result;
            const auto programs = shaders.spirvPrograms();
            std::map<std::pair<std::uint64_t, std::uint64_t>, std::uint32_t> stages;
            std::map<std::uint64_t, std::uint32_t> vertices;
            for (const auto& [request, program] : programs)
            {
                const auto index = static_cast<std::uint32_t>(result.mPrograms.size());
                result.mPrograms.push_back(request);
                stages.try_emplace(std::pair{ program->mVertexHash, program->mFragmentHash }, index);
                vertices.try_emplace(program->mVertexHash, index);
            }
            std::size_t unmatched = 0;
            for (const auto& key : table.keys())
            {
                if (!materialKey(key))
                    continue;
                std::optional<std::uint32_t> program;
                if (key.mFragment == 0)
                {
                    const auto found = vertices.find(key.mVertex);
                    if (found != vertices.end())
                        program = found->second;
                }
                else
                {
                    const auto found = stages.find({ key.mVertex, key.mFragment });
                    if (found != stages.end())
                        program = found->second;
                }
                // Composite and other finite programs prepare every launch.
                if (!program)
                {
                    ++unmatched;
                    continue;
                }
                result.mPipelines.push_back({ key, *program });
            }
            if (unmatched != 0)
                Log(Debug::Info) << "Catalog skipped " << unmatched << " pipelines without a material request";
            return result;
        }
    } // namespace

    void RenderingManager::prepareMaterials(const std::filesystem::path& shaderDirectory, Loading::Listener& listener)
    {
        if (mClockwork == nullptr || mGpuScene == nullptr)
            return;
        try
        {
            mClockwork->quiesce();
            if (Settings::effectiveWeather().mPuddleReflections && mPuddleReflections == nullptr)
            {
                createPuddleReflections();
                mPuddleReflections->setNodeMask(0u);
            }
            mClockwork->checkPreparation();
            if (mGpuScene->pipelines() == nullptr)
                throw Clockwork::PreparationError{};
            Clockwork::PipelineTable& table = *mGpuScene->pipelines();
            // Preparation fills the bounded pool, then returns it.
            const std::size_t pool = table.workers();
            const std::size_t desired
                = Clockwork::compileWorkers(Misc::getUsableThreadCount(), 0, Misc::getPhysicalMemoryBytes());
            table.setHelpers(desired > pool ? desired - pool : 0);
            struct PoolReset
            {
                Clockwork::PipelineTable& mTable;
                ~PoolReset() { mTable.setHelpers(0); }
            } poolReset{ table };
            // Loading frames keep presenting while compute passes compile.
            mGpuScene->asyncCompute(true);
            struct ComputeReset
            {
                GpuScene& mScene;
                ~ComputeReset() { mScene.asyncCompute(false); }
            } computeReset{ *mGpuScene };
            mClockwork->preparePost();
            Resource::SceneManager& scenes = *mResourceSystem->getSceneManager();
            Shader::ShaderManager& shaders = scenes.getShaderManager();
            const Clockwork::SceneDevice device = mClockwork->sceneDevice();
            const auto profiles = mClockwork->materialProfiles();
            if (profiles.empty())
                throw Clockwork::PreparationError{};
            mCompileSlots = profiles.front().mSlotSurface;
            mShaderDirectory = shaderDirectory;
            const auto covers = [&](auto wanted) { return std::any_of(profiles.begin(), profiles.end(), wanted); };
            mPreparedNormals
                = covers([](const auto& profile) { return profile.mNormalsFormat != VK_FORMAT_UNDEFINED; });
            mPreparedDistortion
                = covers([](const auto& profile) { return profile.mDistortionFormat != VK_FORMAT_UNDEFINED; });
            mPreparedPostDepth = covers([](const auto& profile) { return profile.mPostDepth; });
            Loading::ScopedLoad loading(&listener);
            const auto l10n = MWBase::Environment::get().getL10nManager()->getContext("OMWEngine");
            listener.setLabel(l10n->formatMessage("FindingShaders", {}, {}));
            listener.setProgressRange(1);
            const VFS::Manager& vfs = *mResourceSystem->getVFS();
            const auto readers = modelReaders(vfs);
            MWBase::World& world = *MWBase::Environment::get().getWorld();
            const auto& worlds = world.getStore().get<ESM4::World>();
            const bool esm4 = worlds.begin() != worlds.end();
            const auto grass
                = mGroundcover != nullptr ? mGroundcover->listModels() : std::vector<VFS::Path::Normalized>{};
            const Shader::MaterialMode mode = mGpuScene->getMaterialMode();
            const std::string recipeSettings
                = recipeConfiguration(scenes, mode, mResourceSystem->getNifFileManager()->getEncoder());
            const std::string configuration
                = materialConfiguration(mode, profiles, readers, world.getAllWeather(), grass, esm4) + recipeSettings;
            const auto identity = [&](const std::optional<Clockwork::MaterialStamps>& stamps) {
                return stamps ? Clockwork::materialIdentity(*stamps, shaderDirectory, shaders.getGlobalDefines(),
                           device.mTarget, device.mDevice->caps(), configuration)
                              : std::nullopt;
            };
            const auto stamps = Clockwork::materialStamps(vfs);
            const auto original = identity(stamps);
            if (!original)
                Log(Debug::Warning) << "Material source stamps unavailable; catalog caching disabled";
            const auto cachePath = device.mCachePath / "material-catalog.bin";
            const auto since = table.progress();
            Clockwork::CompileBar bar;
            // Units known up front fill the bar during discovery.
            Clockwork::DiscoveryBar discovery(since);
            // Discovery may queue more builds; totals wait for its end.
            const auto buildLabel = [&l10n](bool total) {
                return [&l10n, total](std::size_t done, std::size_t all) {
                    if (!total)
                        return l10n->formatMessage(
                            "CompilingShadersBuilt", { "built" }, { static_cast<std::int64_t>(done) });
                    return l10n->formatMessage("CompilingShaders", { "done", "total" },
                        { static_cast<std::int64_t>(done), static_cast<std::int64_t>(all) });
                };
            };
            const auto drain = [&](bool complete = false) {
                for (;;)
                {
                    if (complete && !mClockwork->compilingPost())
                        Clockwork::showCompiles(table, listener, since, bar, buildLabel(true));
                    else
                        Clockwork::showCompiles(
                            table, listener, since,
                            [&](const Clockwork::CompileProgress& now) { return discovery.step(now); },
                            buildLabel(false));
                    mClockwork->quiesce();
                    mClockwork->checkPreparation();
                    if (table.progress().pending() == 0 && !mClockwork->compilingPost()
                        && !mGpuScene->compilingCompute())
                        break;
                    listener.increaseProgress(0);
                    stopOnQuit();
                    std::this_thread::sleep_for(std::chrono::milliseconds(33));
                }
                discovery.settle(table.progress());
            };
            const auto verifySources = [&] {
                if (!original)
                    return;
                // Loading frames keep presenting while every file is stamped.
                auto current = std::async(std::launch::async, [&] { return identity(Clockwork::materialStamps(vfs)); });
                while (current.wait_for(std::chrono::milliseconds(33)) != std::future_status::ready)
                    listener.increaseProgress(0);
                if (current.get() != original)
                {
                    Log(Debug::Error) << "Material sources changed during shader preparation";
                    throw Clockwork::PreparationError{};
                }
            };
            const auto replay = [&](const Clockwork::MaterialCatalog& catalog) {
                if (catalog.mPrograms.empty() || catalog.mPipelines.empty())
                    return false;
                const auto programs = std::make_shared<std::vector<Program>>(catalog.mPrograms.size());
                for (std::size_t first = 0; first < catalog.mPrograms.size(); first += sMaterialBatch)
                {
                    const std::size_t end = std::min(first + sMaterialBatch, catalog.mPrograms.size());
                    for (std::size_t i = first; i < end; ++i)
                        table.post(
                            [programs, &shaders, request = catalog.mPrograms[i], i] {
                                Program program = shaders.getSpirvProgram(request);
                                if (program == nullptr)
                                    throw Clockwork::PreparationError{};
                                (*programs)[i] = std::move(program);
                            },
                            true);
                    discovery.take(end, catalog.mPrograms.size());
                    drain();
                }
                for (const auto& pipeline : catalog.mPipelines)
                    if (!materialKey(pipeline.mKey) || !matchesProgram(pipeline.mKey, (*programs)[pipeline.mProgram]))
                        return false;
                for (const auto& pipeline : catalog.mPipelines)
                    table.request(pipeline.mKey, (*programs)[pipeline.mProgram]);
                drain(true);
                for (const auto& pipeline : catalog.mPipelines)
                    if (table.request(pipeline.mKey, (*programs)[pipeline.mProgram]) == VK_NULL_HANDLE)
                        throw Clockwork::PreparationError{};
                return true;
            };
            const auto cached = original ? Clockwork::readMaterialCatalog(cachePath, *original) : std::nullopt;
            if (cached && replay(*cached))
            {
                drain();
                verifySources();
                mClockwork->completeMaterials();
                mGpuScene->postTwins(false);
                mClockwork->savePipelineCache();
                Log(Debug::Info) << "Replayed " << cached->mPipelines.size() << " material pipelines";
                return;
            }
            discovery = Clockwork::DiscoveryBar(table.progress());

            std::map<MaterialKey, std::uint32_t> unique;
            // Instanced programs are cached and immutable; held ones keep addresses.
            std::unordered_map<const osg::Program*, std::pair<osg::ref_ptr<const osg::Program>, std::uint32_t>>
                programSources;
            std::map<std::tuple<std::string, Shader::ShaderManager::DefineMap, Shader::ProgramCapability>,
                std::uint32_t>
                sourceIds;
            std::vector<Shader::ShaderManager::ProgramSource> sources;
            const auto describe = [&](const osg::Program& program) {
                const auto found = programSources.find(&program);
                if (found != programSources.end())
                    return found->second.second;
                auto source = shaders.describeProgram(program);
                if (!source)
                    throw Clockwork::PreparationError{};
                const auto [entry, inserted]
                    = sourceIds.try_emplace({ source->mTemplate, source->mDefines, source->mCapabilities },
                        static_cast<std::uint32_t>(sources.size()));
                if (inserted)
                    sources.push_back(std::move(*source));
                programSources.emplace(
                    &program, std::pair{ osg::ref_ptr<const osg::Program>(&program), entry->second });
                return entry->second;
            };
            Clockwork::MaterialIndex index;
            std::vector<MaterialRecipe> batch;
            // Batches with compiling twins; workers build while the scan continues.
            std::deque<std::vector<MaterialRecipe>> waiting;
            const auto offer = [&](const std::vector<MaterialRecipe>& recipes) {
                return mGpuScene->prepareMaterials(recipes, profiles, profiles.front().mShadowFormat);
            };
            std::chrono::steady_clock::time_point retry;
            const auto settle = [&](bool all = false) {
                mClockwork->quiesce();
                mClockwork->checkPreparation();
                mGpuScene->postTwins(true);
                const auto start = std::chrono::steady_clock::now();
                if (!all && start < retry)
                    return;
                // Twins finish in queue order; the oldest batch goes first.
                while (!waiting.empty() && (all || std::chrono::steady_clock::now() - start < sSettleTime))
                {
                    if (!offer(waiting.front()))
                    {
                        retry = start + sRetryDelay;
                        break;
                    }
                    waiting.pop_front();
                }
            };
            // Workers match recipes against the last published copy.
            std::shared_ptr<const KnownMaterials> known;
            std::mutex knownMutex;
            const auto publish = [&] {
                if (known != nullptr && known->mMaterials.size() == unique.size()
                    && known->mSources.size() == programSources.size())
                    return;
                auto next = std::make_shared<KnownMaterials>();
                next->mMaterials = unique;
                for (const auto& [program, source] : programSources)
                    next->mSources.emplace(program, source.second);
                const std::lock_guard<std::mutex> lock(knownMutex);
                known = std::move(next);
            };
            const auto flush = [&] {
                settle();
                if (!batch.empty() && !offer(batch))
                    waiting.push_back(std::move(batch));
                batch.clear();
                mResourceSystem->clearCache();
                publish();
            };
            // Halves per material: first twins posted, then pipelines queued.
            const auto offered = [&] {
                std::size_t halves = 2 * (index.mMaterials.size() - batch.size());
                for (const auto& recipes : waiting)
                    halves -= recipes.size();
                return halves;
            };
            const auto finish = [&] {
                flush();
                while (!waiting.empty())
                {
                    const auto before = table.progress();
                    discovery.take(offered(), 2 * index.mMaterials.size());
                    drain();
                    settle(true);
                    if (!waiting.empty() && table.progress().mQueued == before.mQueued
                        && before.mQueued == before.mBuilt)
                        throw Clockwork::PreparationError{};
                }
            };
            const auto append = [&](std::vector<MaterialRecipe> recipes, Clockwork::MaterialAsset* asset = nullptr) {
                for (MaterialRecipe& recipe : recipes)
                {
                    const std::uint32_t source = describe(*recipe.mProgram);
                    const auto [entry, inserted] = unique.try_emplace(
                        MaterialKey{ source, recipe.mActor, recipe.mGrass, recipe.mSky, recipe.mState },
                        static_cast<std::uint32_t>(index.mMaterials.size()));
                    if (asset != nullptr)
                        asset->mMaterials.push_back(entry->second);
                    if (inserted)
                    {
                        index.mMaterials.push_back(Clockwork::MaterialDescription{ sources[source], recipe });
                        batch.push_back(std::move(recipe));
                        if (batch.size() == sMaterialBatch)
                            flush();
                    }
                    if (unique.size() > sMaterialLimit)
                        throw Clockwork::PreparationError{};
                }
            };
            std::vector<osg::ref_ptr<osg::StateSet>> inherited;
            if (const osg::StateSet* camera = mViewer->getCamera()->getStateSet())
                inherited.emplace_back(new osg::StateSet(*camera, osg::CopyOp::DEEP_COPY_STATEATTRIBUTES));
            osg::NodePathList paths = mSceneRoot->getParentalNodePaths(mViewer->getSceneData());
            std::erase_if(paths, [&](const osg::NodePath& path) {
                return path.empty() || path.front() != mViewer->getSceneData()
                    || std::any_of(path.begin(), path.end(),
                        [](const osg::Node* node) { return dynamic_cast<const osg::Camera*>(node) != nullptr; });
            });
            if (paths.size() != 1)
                throw Clockwork::PreparationError{};
            for (const osg::Node* node : paths.front())
            {
                osg::ref_ptr<osg::StateSet> state = node->getStateSet() != nullptr
                    ? new osg::StateSet(*node->getStateSet(), osg::CopyOp::DEEP_COPY_STATEATTRIBUTES)
                    : new osg::StateSet;
                if (node == mSceneRoot.get())
                    mStateUpdater->setDefaults(state);
                inherited.push_back(std::move(state));
            }
            std::vector<const osg::StateSet*> states;
            states.reserve(inherited.size() + 1);
            for (const auto& state : inherited)
                states.push_back(state);
            osg::ref_ptr<osg::StateSet> firstPerson = new osg::StateSet;
            firstPerson->setRenderBinDetails(
                RenderBin_FirstPerson, "DepthClear", osg::StateSet::OVERRIDE_RENDERBIN_DETAILS);
            const auto recipeIdentity = Clockwork::materialRecipeIdentity(recipeSettings, states);
            const auto indexPath = device.mCachePath / "material-index.bin";
            // The index loads while fixed materials collect.
            auto indexRead = std::async(std::launch::async, [&]() -> std::optional<Clockwork::MaterialIndex> {
                return original ? Clockwork::readMaterialIndex(indexPath, recipeIdentity, *stamps) : std::nullopt;
            });
            append(collectActorMaterials(*scenes.getErrorTemplate(), shaders, mode, states, *firstPerson));
            append(mSky->collectMaterials(mode, states));
            append(mSky->collectWeatherMaterials(world.getAllWeather(), mode, states));
            append(mWater->collectMaterials(mode, states));
            if (mPuddleReflections != nullptr)
                append(collectMaterials(*mPuddleReflections, shaders, mode, false, false, states));
            const auto terrain = [&](Terrain::World& owner) {
                for (const auto& material : owner.getMaterialStates())
                {
                    auto path = states;
                    path.push_back(material);
                    const auto merged = mergeSurfaceState(path);
                    const auto* program
                        = dynamic_cast<const osg::Program*>(merged->getAttribute(osg::StateAttribute::PROGRAM));
                    if (program == nullptr)
                        throw Clockwork::PreparationError{};
                    const auto instanced = shaders.getInstancedProgram(*program, mode, false, true);
                    if (instanced == nullptr)
                        throw Clockwork::PreparationError{};
                    append({ MaterialRecipe{ copyMaterialState(*merged), instanced } });
                }
            };
            terrain(*mTerrain);
            if (esm4)
                terrain(*getWorldspaceChunkMgr(ESM::RefId::formIdRefId(worlds.begin()->mId)).mTerrain);
            flush();
            auto cachedIndex = indexRead.get();
            const auto isModel = [&](VFS::Path::NormalizedView path) {
                const auto reader = readers.find(std::string(Misc::getFileExtension(path.value())));
                return reader != readers.end() && (reader->second.mNode || reader->second.mStream);
            };
            std::vector<VFS::Path::Normalized> modelPaths;
            for (const auto& path : vfs.getRecursiveDirectoryIterator())
                if (isModel(path))
                    modelPaths.emplace_back(path);
            const std::size_t models = modelPaths.size() + grass.size();
            listener.setProgressRange(std::max<std::size_t>(models, 1));
            std::size_t count = 0;
            auto lastPump = std::chrono::steady_clock::now();
            const auto pump = [&] {
                const auto now = std::chrono::steady_clock::now();
                if (now - lastPump >= std::chrono::milliseconds(33))
                {
                    listener.setLabel(l10n->formatMessage("ScanningModels", { "done", "total" },
                        { static_cast<std::int64_t>(count), static_cast<std::int64_t>(models) }));
                    listener.setProgress(count);
                    lastPump = now;
                    stopOnQuit();
                }
            };
            std::size_t reused = 0;
            // Static front faces need the winding attach() gives left parts.
            const std::set<std::string> leftModels = !device.mDevice->caps().mDynamicFrontFace
                ? leftPartModels(world.getStore())
                : std::set<std::string>{};
            std::set<std::uint32_t> leftMaterials;
            const auto noteLeft = [&](VFS::Path::NormalizedView path, const Clockwork::MaterialAsset& asset) {
                if (leftModels.contains(std::string(path.value())))
                    leftMaterials.insert(asset.mMaterials.begin(), asset.mMaterials.end());
            };
            // Each cached material maps to one unique material.
            std::vector<std::uint32_t> reusedIds(cachedIndex ? cachedIndex->mMaterials.size() : 0, sNoMaterial);
            // Pixel-free images, kept for the whole scan.
            Resource::ImageManager headers(&vfs, 0, true);
            const auto reuse = [&](VFS::Path::NormalizedView path, bool grassModel) {
                if (!cachedIndex)
                    return false;
                const auto key = std::pair{ std::string(path.value()), grassModel };
                const auto found = cachedIndex->mAssets.find(key);
                if (found == cachedIndex->mAssets.end())
                    return false;
                Clockwork::MaterialAsset asset;
                asset.mDependencies = std::move(found->second.mDependencies);
                for (const auto id : found->second.mMaterials)
                {
                    if (reusedIds[id] != sNoMaterial)
                    {
                        asset.mMaterials.push_back(reusedIds[id]);
                        continue;
                    }
                    auto& material = cachedIndex->mMaterials[id];
                    if (material.mRecipe.mProgram == nullptr)
                        material.mRecipe.mProgram = shaders.getProgram(material.mSource.mTemplate,
                            material.mSource.mDefines, nullptr, {}, material.mSource.mCapabilities);
                    append({ material.mRecipe }, &asset);
                    reusedIds[id] = asset.mMaterials.back();
                }
                if (!grassModel)
                    noteLeft(path, asset);
                index.mAssets.emplace(key, std::move(asset));
                ++reused;
                return true;
            };
            // Workers reuse equal recipe states instead of building them.
            RecipeStates recipeStates;
            // Workers run this; the main thread merges in order.
            const auto scan = [&](VFS::Path::NormalizedView path, bool grassModel) {
                ModelScan result;
                VFS::FileDependencies dependencies(vfs);
                // Grass keeps full images and the template build.
                if (grassModel)
                    result.mRecipes = mGroundcover->collectMaterials(path, mode, states);
                else
                    result.mRecipes = uniqueRecipes(collectActorMaterials(*scenes.loadMaterialTemplate(path, headers),
                        shaders, mode, states, *firstPerson, &recipeStates));
                std::shared_ptr<const KnownMaterials> snapshot;
                {
                    const std::lock_guard<std::mutex> lock(knownMutex);
                    snapshot = known;
                }
                if (snapshot != nullptr)
                    matchKnown(result, *snapshot);
                if (!path.value().ends_with(".nif") || !dependencies.mComplete
                    || !dependencies.mPaths.contains(VFS::Path::Normalized(path)))
                    return result;
                for (const auto& dependency : dependencies.mPaths)
                {
                    const auto stamp = Clockwork::materialSourceStamp(vfs, dependency);
                    if (!stamp)
                        return result;
                    result.mDependencies.emplace(dependency.value(), *stamp);
                }
                result.mIndexed = true;
                return result;
            };
            const auto merge = [&](VFS::Path::NormalizedView path, bool grassModel, ModelScan result) {
                Clockwork::MaterialAsset asset;
                asset.mMaterials = std::move(result.mKnown);
                append(std::move(result.mRecipes), &asset);
                if (!grassModel)
                    noteLeft(path, asset);
                if (!result.mIndexed)
                    return;
                std::sort(asset.mMaterials.begin(), asset.mMaterials.end());
                asset.mMaterials.erase(
                    std::unique(asset.mMaterials.begin(), asset.mMaterials.end()), asset.mMaterials.end());
                asset.mDependencies = std::move(result.mDependencies);
                index.mAssets.emplace(std::pair{ std::string(path.value()), grassModel }, std::move(asset));
            };
            const auto modelDone = [&] {
                if (++count % sMaterialBatch == 0)
                    flush();
                if (count % 4096 == 0)
                    Log(Debug::Info) << "Scanned " << count << " models, " << unique.size() << " materials";
                pump();
            };
            {
                // Models, then grass; results return in this order.
                std::vector<std::pair<VFS::Path::NormalizedView, bool>> pending;
                for (const auto& path : modelPaths)
                    if (!cachedIndex || !cachedIndex->mAssets.contains(std::pair{ path.value(), false }))
                        pending.emplace_back(path, false);
                for (const auto& path : grass)
                    if (!cachedIndex || !cachedIndex->mAssets.contains(std::pair{ path.value(), true }))
                        pending.emplace_back(path, true);
                // The main thread merges and pumps; workers take the rest.
                const std::size_t workers = scanWorkers(Misc::getUsableThreadCount(), Misc::getPhysicalMemoryBytes());
                ModelScanner scanner(pending.size(), std::min(workers, std::max<std::size_t>(pending.size(), 1)),
                    [&](std::size_t i) { return scan(pending[i].first, pending[i].second); });
                const auto take = [&](VFS::Path::NormalizedView path, bool grassModel) {
                    if (!reuse(path, grassModel))
                    {
                        std::optional<ModelScan> result;
                        while (!(result = scanner.next(std::chrono::milliseconds(33))))
                            pump();
                        if (result->mError != nullptr)
                            std::rethrow_exception(result->mError);
                        merge(path, grassModel, std::move(*result));
                    }
                    modelDone();
                };
                for (const auto& path : modelPaths)
                    take(path, false);
                for (const auto& path : grass)
                    take(path, true);
            }
            Log(Debug::Info) << "Material discovery reused " << reused << ", scanned " << count - reused << " models";
            // Builds queued during the scan show from here.
            discovery.take(offered(), 2 * index.mMaterials.size());
            const auto scanned = table.progress();
            listener.setLabel(buildLabel(false)(scanned.mBuilt - since.mBuilt, 0));
            listener.setProgressRange(Clockwork::CompileBar::sRange);
            listener.setProgress(discovery.step(scanned));
            finish();
            if (!leftMaterials.empty())
            {
                std::vector<MaterialRecipe> left;
                left.reserve(leftMaterials.size());
                for (const std::uint32_t id : leftMaterials)
                    left.push_back(index.mMaterials[id].mRecipe);
                Log(Debug::Verbose) << "Preparing " << left.size() << " left part materials clockwise";
                while (!mGpuScene->prepareMaterials(left, profiles, profiles.front().mShadowFormat, true))
                {
                    const auto before = table.progress();
                    drain();
                    if (table.progress().mQueued == before.mQueued && before.mQueued == before.mBuilt)
                        throw Clockwork::PreparationError{};
                }
            }
            drain(true);
            // Loading frames keep presenting between the closing steps.
            const auto catalog = collectCatalog(table, shaders);
            listener.increaseProgress(0);
            verifySources();
            listener.increaseProgress(0);
            if (original && !Clockwork::writeMaterialIndex(indexPath, recipeIdentity, index))
                Log(Debug::Warning) << "Could not save material index";
            listener.increaseProgress(0);
            if (original && !Clockwork::writeMaterialCatalog(cachePath, *original, catalog))
                Log(Debug::Warning) << "Could not save material catalog";
            mClockwork->completeMaterials();
            mGpuScene->postTwins(false);
            mClockwork->savePipelineCache();
            Log(Debug::Info) << "Prepared " << count << " models, " << unique.size() << " materials, "
                             << catalog.mPipelines.size() << " pipelines";
        }
        catch (const PreparationStopped&)
        {
            // No index or catalog; the next launch prepares again.
            mClockwork->quiesce();
            mGpuScene->postTwins(false);
            Log(Debug::Info) << "Shader preparation stopped: quit requested";
        }
        catch (...)
        {
            mClockwork->quiesce();
            mGpuScene->postTwins(false);
            Clockwork::rethrowPreparation(std::current_exception());
        }
    }
} // namespace MWRender
