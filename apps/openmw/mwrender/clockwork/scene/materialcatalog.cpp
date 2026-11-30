#include "materialcatalog.hpp"

#include <components/files/hash.hpp>
#include <components/misc/hash.hpp>
#include <components/misc/strings/conversion.hpp>
#include <components/misc/thread.hpp>
#include <components/sceneutil/depth.hpp>
#include <components/serialization/binaryreader.hpp>
#include <components/serialization/binarywriter.hpp>
#include <components/serialization/format.hpp>
#include <components/settings/settings.hpp>
#include <components/shader/removedalphafunc.hpp>
#include <components/version/version.hpp>
#include <components/vfs/manager.hpp>
#include <components/vfs/recursivedirectoryiterator.hpp>

#include <osg/AlphaFunc>
#include <osg/BlendEquation>
#include <osg/BlendFunc>
#include <osg/ColorMaski>
#include <osg/CullFace>
#include <osg/Depth>
#include <osg/FrontFace>
#include <osg/PolygonMode>
#include <osg/PolygonOffset>
#include <osg/Stencil>

#include <zlib.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <exception>
#include <format>
#include <fstream>
#include <map>
#include <random>
#include <span>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace MWRender::Clockwork
{
    namespace
    {
        constexpr std::uint32_t sMagic = 0x434d5743;
        constexpr std::uint32_t sVersion = 3;
        constexpr std::uint32_t sIndexMagic = 0x494d5743;
        // Version discovery rules and encoded material state together.
        constexpr std::uint32_t sIndexVersion = 1;
        constexpr std::size_t sHeaderBytes = 32;
        constexpr std::size_t sMaxBytes = std::size_t{ 64 } << 20;
        constexpr std::uint32_t sMaxPrograms = 65536;
        constexpr std::uint32_t sMaxPipelines = 262144;
        constexpr std::uint32_t sMaxDefines = 1024;
        constexpr std::size_t sMaxShaderFiles = 65536;
        constexpr std::uint32_t sMaxString = 65536;
        constexpr std::size_t sKeyFields = std::tuple_size_v<decltype(PipelineKey{}.fields())> - 1;

        bool validRequest(const Shader::ShaderManager::SpirvRequest& value)
        {
            return !std::get<0>(value).empty() && static_cast<unsigned>(std::get<2>(value)) <= 7
                && static_cast<unsigned>(std::get<3>(value)) <= static_cast<unsigned>(Shader::MaterialMode::Bindless)
                && static_cast<unsigned>(std::get<4>(value)) <= static_cast<unsigned>(Shader::SpirvTarget::Vulkan12);
        }

        // One description per record, for reading and writing.
        template <Serialization::Mode mode>
        struct CacheFormat : Serialization::Format<mode, CacheFormat<mode>>
        {
            static constexpr bool sRead = mode == Serialization::Mode::Read;

            template <class T>
            using Value = std::conditional_t<sRead, T, const T>;

            /// Reading an index keeps models with these stamps.
            const MaterialStamps* mStamps = nullptr;

            using Serialization::Format<mode, CacheFormat<mode>>::operator();

            template <class Visitor, class T>
            void number(Visitor& visitor, T& value) const
            {
                if constexpr (std::is_enum_v<T>)
                {
                    auto raw = static_cast<std::underlying_type_t<std::remove_const_t<T>>>(value);
                    number(visitor, raw);
                    if constexpr (sRead)
                        value = static_cast<T>(raw);
                }
                else if constexpr (std::is_same_v<std::remove_const_t<T>, bool>)
                {
                    auto byte = static_cast<std::uint8_t>(value);
                    visitor(*this, byte);
                    if (byte > 1)
                        throw std::runtime_error("Invalid material catalog");
                    if constexpr (sRead)
                        value = byte != 0;
                }
                else
                {
                    static_assert(std::is_arithmetic_v<T>);
                    visitor(*this, value);
                    if constexpr (std::is_floating_point_v<T>)
                        if (!std::isfinite(value))
                            throw std::runtime_error("Invalid material catalog");
                }
            }

            template <class Visitor, class... T>
            void numbers(Visitor& visitor, T&&... values) const
            {
                (number(visitor, values), ...);
            }

            template <class Visitor>
            std::uint32_t count(Visitor& visitor, std::size_t size, std::uint32_t limit) const
            {
                if (size > limit)
                    throw std::runtime_error("Material catalog exceeds limit");
                auto value = static_cast<std::uint32_t>(size);
                visitor(*this, value);
                if (value > limit)
                    throw std::runtime_error("Material catalog exceeds limit");
                return value;
            }

            template <class Visitor, class String>
            void text(Visitor& visitor, String& value) const
            {
                const std::uint32_t size = count(visitor, value.size(), sMaxString);
                if constexpr (sRead)
                    value.resize(size);
                visitor(*this, value.data(), size);
            }

            template <class Visitor, class Vector, class Item>
            void items(Visitor& visitor, Vector& vector, std::uint32_t limit, Item item) const
            {
                const std::uint32_t size = count(visitor, vector.size(), limit);
                if constexpr (sRead)
                    vector.resize(size);
                for (auto& element : vector)
                    item(element);
            }

            // Reading hands fresh pairs to `entry`, which stores them.
            template <class Visitor, class Map, class Entry>
            void entries(Visitor& visitor, const Map& map, std::uint32_t limit, Entry entry) const
            {
                const std::uint32_t size = count(visitor, map.size(), limit);
                if constexpr (sRead)
                {
                    for (std::uint32_t i = 0; i < size; ++i)
                    {
                        typename Map::key_type key{};
                        typename Map::mapped_type value{};
                        entry(key, value);
                    }
                }
                else
                {
                    for (const auto& [key, value] : map)
                        entry(key, value);
                }
            }

            // Getters list the stored values; reading passes them to make.
            template <class T, class Visitor, class Attribute, class Get, class Make>
            void attributeValues(Visitor& visitor, Attribute& value, Get get, Make make) const
            {
                std::invoke_result_t<Get, const T&> values;
                if constexpr (!sRead)
                    values = get(dynamic_cast<const T&>(*value));
                std::apply([&](auto&... field) { numbers(visitor, field...); }, values);
                if constexpr (sRead)
                    value = std::apply(make, values);
            }

            template <class Visitor, class Attribute>
            void attribute(Visitor& visitor, const osg::StateAttribute::TypeMemberPair& type, Attribute& value) const
            {
                using Made = osg::ref_ptr<osg::StateAttribute>;
                switch (type.first)
                {
                    case osg::StateAttribute::ALPHAFUNC:
                        return attributeValues<osg::AlphaFunc>(
                            visitor, value,
                            [](const osg::AlphaFunc& alpha) {
                                return std::tuple(dynamic_cast<const Shader::RemovedAlphaFunc*>(&alpha) != nullptr,
                                    alpha.getFunction(), alpha.getReferenceValue());
                            },
                            [](bool removed, auto... values) -> Made {
                                if (removed)
                                    return new Shader::RemovedAlphaFunc(values...);
                                return new osg::AlphaFunc(values...);
                            });
                    case osg::StateAttribute::BLENDFUNC:
                        return attributeValues<osg::BlendFunc>(
                            visitor, value,
                            [](const osg::BlendFunc& blend) {
                                return std::tuple(blend.getSourceRGB(), blend.getDestinationRGB(),
                                    blend.getSourceAlpha(), blend.getDestinationAlpha());
                            },
                            [](auto... values) -> Made { return new osg::BlendFunc(values...); });
                    case osg::StateAttribute::BLENDEQUATION:
                        return attributeValues<osg::BlendEquation>(
                            visitor, value,
                            [](const osg::BlendEquation& blend) {
                                return std::tuple(blend.getEquationRGB(), blend.getEquationAlpha());
                            },
                            [](auto... values) -> Made { return new osg::BlendEquation(values...); });
                    case osg::StateAttribute::COLORMASK:
                        return attributeValues<osg::ColorMask>(
                            visitor, value,
                            [](const osg::ColorMask& mask) {
                                return std::tuple(dynamic_cast<const osg::ColorMaski*>(&mask) != nullptr,
                                    mask.getRedMask(), mask.getGreenMask(), mask.getBlueMask(), mask.getAlphaMask());
                            },
                            [member = type.second](bool indexed, auto... values) -> Made {
                                if (indexed)
                                    return new osg::ColorMaski(member, values...);
                                return new osg::ColorMask(values...);
                            });
                    case osg::StateAttribute::CULLFACE:
                        return attributeValues<osg::CullFace>(
                            visitor, value, [](const osg::CullFace& cull) { return std::tuple(cull.getMode()); },
                            [](auto... values) -> Made { return new osg::CullFace(values...); });
                    case osg::StateAttribute::DEPTH:
                        return attributeValues<osg::Depth>(
                            visitor, value,
                            [](const osg::Depth& depth) {
                                return std::tuple(dynamic_cast<const SceneUtil::AutoDepth*>(&depth) != nullptr,
                                    depth.getFunction(), depth.getZNear(), depth.getZFar(), depth.getWriteMask());
                            },
                            [](bool automatic, auto... values) -> Made {
                                if (automatic)
                                    return new SceneUtil::AutoDepth(values...);
                                return new osg::Depth(values...);
                            });
                    case osg::StateAttribute::FRONTFACE:
                        return attributeValues<osg::FrontFace>(
                            visitor, value, [](const osg::FrontFace& face) { return std::tuple(face.getMode()); },
                            [](auto... values) -> Made { return new osg::FrontFace(values...); });
                    case osg::StateAttribute::POLYGONMODE:
                        return attributeValues<osg::PolygonMode>(
                            visitor, value,
                            [](const osg::PolygonMode& polygon) {
                                return std::tuple(
                                    polygon.getMode(osg::PolygonMode::FRONT), polygon.getMode(osg::PolygonMode::BACK));
                            },
                            [](auto front, auto back) -> Made {
                                osg::ref_ptr<osg::PolygonMode> polygon = new osg::PolygonMode;
                                polygon->setMode(osg::PolygonMode::FRONT, front);
                                polygon->setMode(osg::PolygonMode::BACK, back);
                                return polygon;
                            });
                    case osg::StateAttribute::POLYGONOFFSET:
                        return attributeValues<osg::PolygonOffset>(
                            visitor, value,
                            [](const osg::PolygonOffset& offset) {
                                return std::tuple(offset.getFactor(), offset.getUnits());
                            },
                            [](auto... values) -> Made { return new osg::PolygonOffset(values...); });
                    case osg::StateAttribute::STENCIL:
                        return attributeValues<osg::Stencil>(
                            visitor, value,
                            [](const osg::Stencil& stencil) {
                                return std::tuple(stencil.getFunction(), stencil.getFunctionRef(),
                                    stencil.getFunctionMask(), stencil.getStencilFailOperation(),
                                    stencil.getStencilPassAndDepthFailOperation(),
                                    stencil.getStencilPassAndDepthPassOperation(), stencil.getWriteMask());
                            },
                            [](auto function, auto reference, auto mask, auto fail, auto depthFail, auto pass,
                                auto write) -> Made {
                                osg::ref_ptr<osg::Stencil> stencil = new osg::Stencil;
                                stencil->setFunction(function, reference, mask);
                                stencil->setOperation(fail, depthFail, pass);
                                stencil->setWriteMask(write);
                                return stencil;
                            });
                    default:
                        throw std::runtime_error("Unsupported material state");
                }
            }

            template <class Visitor>
            void stateSet(Visitor& visitor, Value<osg::ref_ptr<osg::StateSet>>& pointer) const
            {
                if constexpr (sRead)
                    pointer = new osg::StateSet;
                if (!pointer)
                    throw std::runtime_error("Invalid material state");
                Value<osg::StateSet>& state = *pointer;
                entries(visitor, state.getModeList(), sMaxDefines, [&](auto& glMode, auto& flags) {
                    numbers(visitor, glMode, flags);
                    if constexpr (sRead)
                        state.setMode(glMode, flags);
                });
                entries(visitor, state.getDefineList(), sMaxDefines, [&](auto& name, auto& define) {
                    text(visitor, name);
                    text(visitor, define.first);
                    number(visitor, define.second);
                    if constexpr (sRead)
                        state.setDefine(name, define.first, define.second);
                });
                entries(visitor, state.getAttributeList(), sMaxDefines, [&](auto& type, auto& entry) {
                    numbers(visitor, type.first, type.second, entry.second);
                    attribute(visitor, type, entry.first);
                    if constexpr (sRead)
                    {
                        if (type.second != entry.first->getMember())
                            throw std::runtime_error("Invalid material state member");
                        state.setAttribute(entry.first, entry.second);
                    }
                });
                auto hint = state.getRenderingHint();
                auto bin = state.getBinNumber();
                auto binMode = state.getRenderBinMode();
                auto nest = state.getNestRenderBins();
                std::string binName = state.getBinName();
                numbers(visitor, hint, bin, binMode, nest);
                text(visitor, binName);
                if constexpr (sRead)
                {
                    state.setRenderingHint(hint);
                    state.setNestRenderBins(nest);
                    state.setRenderBinDetails(bin, binName, binMode);
                }
            }

            template <class Visitor>
            void operator()(Visitor&& visitor, Value<Shader::ShaderManager::SpirvRequest>& value) const
            {
                text(visitor, std::get<0>(value));
                auto& defines = std::get<1>(value);
                entries(visitor, defines, sMaxDefines, [&](auto& name, auto& define) {
                    text(visitor, name);
                    text(visitor, define);
                    if constexpr (sRead)
                        if (!defines.emplace(std::move(name), std::move(define)).second)
                            throw std::runtime_error("Duplicate material define");
                });
                numbers(visitor, std::get<2>(value), std::get<3>(value), std::get<4>(value), std::get<5>(value),
                    std::get<6>(value));
                if (!validRequest(value))
                    throw std::runtime_error("Invalid material catalog");
            }

            template <class Visitor>
            void operator()(Visitor&& visitor, Value<PipelineKey>& value) const
            {
                if (value.mLayout != VK_NULL_HANDLE)
                    throw std::runtime_error("Material catalog contains a layout");
                auto copy = std::apply([](const auto&... field) { return std::tuple(field...); }, value.fields());
                [&]<std::size_t... I>(std::index_sequence<I...>)
                {
                    numbers(visitor, std::get<I>(copy)...);
                }
                (std::make_index_sequence<sKeyFields>{});
                if constexpr (sRead)
                    value = std::make_from_tuple<PipelineKey>(copy);
            }

            template <class Visitor>
            void operator()(Visitor&& visitor, Value<MaterialCatalog>& value) const
            {
                items(visitor, value.mPrograms, sMaxPrograms, [&](auto& program) { (*this)(visitor, program); });
                items(visitor, value.mPipelines, sMaxPipelines, [&](auto& pipeline) {
                    (*this)(visitor, pipeline.mKey);
                    number(visitor, pipeline.mProgram);
                    if (pipeline.mProgram >= value.mPrograms.size())
                        throw std::runtime_error("Invalid material catalog");
                });
            }

            template <class Visitor>
            void operator()(Visitor&& visitor, Value<MaterialIndex>& value) const
            {
                items(visitor, value.mMaterials, sMaxPrograms, [&](auto& material) {
                    auto& source = material.mSource;
                    Shader::ShaderManager::SpirvRequest request{ source.mTemplate, source.mDefines,
                        source.mCapabilities, Shader::MaterialMode::Legacy, Shader::SpirvTarget::Vulkan14, false,
                        false };
                    (*this)(visitor, request);
                    if constexpr (sRead)
                        source = { std::move(std::get<0>(request)), std::move(std::get<1>(request)),
                            std::get<2>(request) };
                    stateSet(visitor, material.mRecipe.mState);
                    numbers(visitor, material.mRecipe.mActor, material.mRecipe.mGrass, material.mRecipe.mSky);
                });
                using Stamps = std::unordered_map<std::string_view, MaterialIdentity>;
                const Stamps current = sRead ? Stamps(mStamps->begin(), mStamps->end()) : Stamps();
                entries(visitor, value.mAssets, sMaxPipelines, [&](auto& key, auto& asset) {
                    text(visitor, key.first);
                    number(visitor, key.second);
                    entries(visitor, asset.mDependencies, 4096, [&](auto& name, auto& stamp) {
                        text(visitor, name);
                        numbers(visitor, stamp[0], stamp[1]);
                        if constexpr (sRead)
                            if (!VFS::Path::isNormalized(name)
                                || !asset.mDependencies.emplace(std::move(name), stamp).second)
                                throw std::runtime_error("Invalid material index");
                    });
                    items(visitor, asset.mMaterials, sMaxPrograms, [&](auto& material) {
                        number(visitor, material);
                        if (material >= value.mMaterials.size())
                            throw std::runtime_error("Invalid material index");
                    });
                    if (!VFS::Path::isNormalized(key.first) || !key.first.ends_with(".nif")
                        || !asset.mDependencies.contains(key.first))
                        throw std::runtime_error("Invalid material index");
                    if constexpr (sRead)
                    {
                        // Files missing from the VFS have the empty stamp.
                        const auto unchanged = [&](const auto& dependency) {
                            const auto found = current.find(dependency.first);
                            return (found != current.end() ? found->second : MaterialIdentity{}) == dependency.second;
                        };
                        if (std::ranges::all_of(asset.mDependencies, unchanged) && current.contains(key.first)
                            && !value.mAssets.emplace(std::move(key), std::move(asset)).second)
                            throw std::runtime_error("Invalid material index");
                    }
                });
            }
        };

        std::uint32_t checksum(std::span<const std::byte> bytes)
        {
            return static_cast<std::uint32_t>(crc32(
                crc32(0, nullptr, 0), reinterpret_cast<const Bytef*>(bytes.data()), static_cast<uInt>(bytes.size())));
        }

        // Appends values within the cache size limit.
        struct Appender
        {
            std::vector<std::byte>& mBytes;

            template <class Format, class T>
            void operator()(Format&& format, const T& value)
            {
                (*this)(format, &value, 1);
            }

            template <class Format, class T>
            void operator()(Format&&, const T* data, std::size_t count)
            {
                static_assert(std::is_arithmetic_v<T>);
                const std::size_t offset = mBytes.size();
                if (count * sizeof(T) > sMaxBytes - offset)
                    throw std::runtime_error("Material catalog exceeds limit");
                mBytes.resize(offset + count * sizeof(T));
                Serialization::BinaryWriter writer(mBytes.data() + offset, mBytes.data() + mBytes.size());
                writer(nullptr, data, count);
            }
        };

        // Writes what fill visits after offset zero bytes.
        template <class Fill>
        std::vector<std::byte> serialize(Fill fill, std::size_t offset = 0)
        {
            std::vector<std::byte> bytes(offset);
            Appender appender{ bytes };
            fill(CacheFormat<Serialization::Mode::Write>{}, appender);
            return bytes;
        }

        template <class T>
        std::optional<T> readCache(const std::filesystem::path& path, std::uint32_t magic, std::uint32_t version,
            const MaterialIdentity& identity, const CacheFormat<Serialization::Mode::Read>& format)
        {
            try
            {
                std::ifstream stream(path, std::ios::binary | std::ios::ate);
                if (!stream)
                    return std::nullopt;
                const std::streamoff size = stream.tellg();
                if (size < static_cast<std::streamoff>(sHeaderBytes) || size > static_cast<std::streamoff>(sMaxBytes))
                    return std::nullopt;
                std::vector<std::byte> bytes(static_cast<std::size_t>(size));
                stream.seekg(0);
                if (!stream.read(reinterpret_cast<char*>(bytes.data()), size))
                    return std::nullopt;
                Serialization::BinaryReader reader(bytes.data(), bytes.data() + bytes.size());
                const auto stored = [&](auto expected) {
                    decltype(expected) value{};
                    format.number(reader, value);
                    return value == expected;
                };
                if (!stored(magic) || !stored(version)
                    || !stored(static_cast<std::uint32_t>(magic == sMagic ? sKeyFields : 0)) || !stored(identity[0])
                    || !stored(identity[1])
                    || !stored(checksum(std::span<const std::byte>(bytes).subspan(sHeaderBytes))))
                    return std::nullopt;
                T result;
                format(reader, result);
                const std::byte* end = nullptr;
                reader(format, end);
                if (end != bytes.data() + bytes.size())
                    return std::nullopt;
                return result;
            }
            catch (const std::runtime_error&)
            {
                return std::nullopt;
            }
        }

        template <class T>
        bool writeCache(const std::filesystem::path& path, std::uint32_t magic, std::uint32_t version,
            const MaterialIdentity& identity, const T& value, std::string* failure)
        {
            if (failure != nullptr)
                failure->clear();
            const auto fail = [&](std::string reason) {
                if (failure != nullptr)
                    *failure = std::move(reason);
                return false;
            };
            try
            {
                std::vector<std::byte> bytes
                    = serialize([&](const auto& format, auto& visitor) { format(visitor, value); }, sHeaderBytes);
                Serialization::BinaryWriter header(bytes.data(), bytes.data() + sHeaderBytes);
                CacheFormat<Serialization::Mode::Write>{}.numbers(header, magic, version,
                    static_cast<std::uint32_t>(magic == sMagic ? sKeyFields : 0), identity[0], identity[1],
                    checksum(std::span<const std::byte>(bytes).subspan(sHeaderBytes)));
                std::error_code error;
                if (!path.parent_path().empty())
                    std::filesystem::create_directories(path.parent_path(), error);
                if (error)
                    return fail("create cache directory: " + error.message());
                std::random_device random;
                std::filesystem::path temporary = path;
                temporary += std::format(".{:08x}{:08x}.tmp", random(), random());
                {
                    std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
                    stream.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
                    stream.close();
                    if (!stream)
                    {
                        std::filesystem::remove(temporary, error);
                        return fail("write cache file (" + std::to_string(bytes.size()) + " bytes)");
                    }
                }
                std::filesystem::rename(temporary, path, error);
                if (!error)
                    return true;
                const std::string reason = "publish cache file: " + error.message();
                std::filesystem::remove(temporary, error);
                return fail(reason);
            }
            catch (const std::runtime_error& error)
            {
                return fail(error.what());
            }
        }

        MaterialIdentity sourceStamp(
            const std::filesystem::path& source, std::uintmax_t size, std::filesystem::file_time_type time)
        {
            MaterialIdentity result{};
            const auto add = [&](const auto& value) {
                Misc::hashCombine(result[0], value);
                Misc::hashCombine(result[1], result[0]);
            };
            // Narrow paths throw outside the Windows code page.
            add(Misc::StringUtils::u8StringToString(source.generic_u8string()));
            add(size);
            add(time.time_since_epoch().count());
            return result;
        }

        // Stats run on short-lived threads; errors rethrow here.
        std::vector<MaterialIdentity> stampSources(const std::vector<const std::filesystem::path*>& sources)
        {
            std::vector<MaterialIdentity> stamps(sources.size());
            const std::size_t threads = std::clamp<std::size_t>(Misc::getUsableThreadCount(), 1, 8);
            const std::size_t chunk = (sources.size() + threads - 1) / threads;
            std::vector<std::exception_ptr> errors(threads);
            const auto run = [&](std::size_t part) {
                try
                {
                    const std::size_t end = std::min(sources.size(), (part + 1) * chunk);
                    for (std::size_t i = part * chunk; i < end; ++i)
                        stamps[i] = sourceStamp(*sources[i], std::filesystem::file_size(*sources[i]),
                            std::filesystem::last_write_time(*sources[i]));
                }
                catch (...)
                {
                    errors[part] = std::current_exception();
                }
            };
            std::vector<std::thread> workers;
            for (std::size_t part = 1; part < threads && part * chunk < sources.size(); ++part)
                workers.emplace_back(run, part);
            run(0);
            for (std::thread& worker : workers)
                worker.join();
            for (const std::exception_ptr& error : errors)
                if (error != nullptr)
                    std::rethrow_exception(error);
            return stamps;
        }
    } // namespace

    std::optional<MaterialCatalog> readMaterialCatalog(
        const std::filesystem::path& path, const MaterialIdentity& identity)
    {
        return readCache<MaterialCatalog>(path, sMagic, sVersion, identity, {});
    }

    bool writeMaterialCatalog(
        const std::filesystem::path& path, const MaterialIdentity& identity, const MaterialCatalog& catalog, std::string* failure)
    {
        return writeCache(path, sMagic, sVersion, identity, catalog, failure);
    }

    bool MaterialDescription::operator<(const MaterialDescription& other) const
    {
        const auto fields = [](const MaterialDescription& entry) {
            return std::tie(entry.mSource.mTemplate, entry.mSource.mDefines, entry.mSource.mCapabilities,
                entry.mRecipe.mActor, entry.mRecipe.mGrass, entry.mRecipe.mSky);
        };
        if (fields(*this) != fields(other))
            return fields(*this) < fields(other);
        const int state = mRecipe.mState->compare(*other.mRecipe.mState, true);
        if (state != 0)
            return state < 0;
        return std::pair{ mRecipe.mState->getNestRenderBins(), mRecipe.mState->getRenderingHint() }
        < std::pair{ other.mRecipe.mState->getNestRenderBins(), other.mRecipe.mState->getRenderingHint() };
    }

    MaterialIdentity materialRecipeIdentity(
        std::string_view configuration, const std::vector<const osg::StateSet*>& inherited)
    {
        std::vector<osg::ref_ptr<osg::StateSet>> states;
        states.reserve(inherited.size());
        for (const osg::StateSet* state : inherited)
            states.push_back(copyMaterialState(*state));
        const auto bytes = serialize([&](const auto& format, auto& visitor) {
            format.numbers(visitor, sIndexVersion);
            format.text(visitor, configuration);
            for (const auto& copy : states)
                format.stateSet(visitor, copy);
        });
        std::istringstream stream(
            std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()), std::ios::binary);
        return Files::getHash("material recipes", stream);
    }

    std::optional<MaterialIdentity> materialSourceStamp(const VFS::Manager& vfs, VFS::Path::NormalizedView path)
    {
        try
        {
            if (!vfs.exists(path))
                return MaterialIdentity{};
            const std::filesystem::path& source = vfs.getSourcePath(path);
            if (source.empty())
                return std::nullopt;
            return sourceStamp(source, std::filesystem::file_size(source), std::filesystem::last_write_time(source));
        }
        catch (const std::runtime_error&)
        {
            return std::nullopt;
        }
    }

    std::optional<MaterialIndex> readMaterialIndex(
        const std::filesystem::path& path, const MaterialIdentity& identity, const MaterialStamps& stamps)
    {
        CacheFormat<Serialization::Mode::Read> format;
        format.mStamps = &stamps;
        return readCache<MaterialIndex>(path, sIndexMagic, sIndexVersion, identity, format);
    }

    bool writeMaterialIndex(
        const std::filesystem::path& path, const MaterialIdentity& identity, const MaterialIndex& index, std::string* failure)
    {
        return writeCache(path, sIndexMagic, sIndexVersion, identity, index, failure);
    }

    Settings::CategorySettingValueMap materialSettings()
    {
        Settings::CategorySettingValueMap settings = Settings::Manager::mDefaultSettings;
        for (const auto& [key, value] : Settings::Manager::mUserSettings)
            settings.insert_or_assign(key, value);
        std::erase_if(settings, [](const auto& entry) {
            static constexpr std::string_view categories[]
                = { "Camera", "Cells", "Terrain", "Fog", "Map", "Shaders", "Video", "Weather", "Water", "Shadows",
                      "Models", "Groundcover", "Stereo", "Stereo View", "Post Processing" };
            if (std::find(std::begin(categories), std::end(categories), entry.first.first) == std::end(categories))
                return true;
            static constexpr std::pair<std::string_view, std::string_view> independent[] = {
                { "Fog", "distant land fog start" },
                { "Fog", "distant land fog end" },
                { "Fog", "distant underwater fog start" },
                { "Fog", "distant underwater fog end" },
                { "Fog", "distant interior fog start" },
                { "Fog", "distant interior fog end" },
                { "Fog", "volumetric fog glow radius" },
                { "Fog", "first person carried glow" },
                { "Fog", "meshless light shadows" },
                { "Shaders", "ambient occlusion strength" },
                { "Shaders", "upgrade resolution divisor" },
                { "Shaders", "light radius multiplier" },
                { "Shaders", "interior fill" },
                { "Shaders", "carried light reach multiplier" },
                { "Shadows", "indoor shadow floor margin" },
                { "Shadows", "indoor shadow reach multiplier" },
                { "Shadows", "local shadow source radius" },
                { "Shadows", "carried light shadow source radius" },
                { "Post Processing", "tone mapping exposure" },
                { "Post Processing", "tone mapping desaturation threshold" },
                { "Post Processing", "tone mapping desaturation rate" },
                { "Post Processing", "tone mapping white point" },
                { "Video", "gamma" },
                { "Video", "contrast" },
                { "Video", "framerate limit" },
                { "Video", "vsync mode" },
                { "Video", "window border" },
                { "Video", "minimize on focus loss" },
                { "Video", "screen" },
                { "Video", "window mode" },
                { "Video", "resolution x" },
                { "Video", "resolution y" },
                { "Camera", "field of view" },
                { "Camera", "first person field of view" },
            };
            return std::find(std::begin(independent), std::end(independent),
                       std::pair<std::string_view, std::string_view>{ entry.first.first, entry.first.second })
                != std::end(independent);
        });
        return settings;
    }

    std::optional<MaterialStamps> materialStamps(const VFS::Manager& vfs)
    {
        try
        {
            // Archive files share one source path object.
            std::unordered_map<const std::filesystem::path*, std::uint32_t> ordinals;
            std::vector<const std::filesystem::path*> sources;
            std::vector<std::pair<std::string_view, std::uint32_t>> names;
            for (const auto& name : vfs.getRecursiveDirectoryIterator())
            {
                const std::filesystem::path& source = vfs.getSourcePath(name);
                if (source.empty())
                    return std::nullopt;
                const auto [entry, inserted]
                    = ordinals.try_emplace(&source, static_cast<std::uint32_t>(sources.size()));
                if (inserted)
                    sources.push_back(&source);
                names.emplace_back(name.value(), entry->second);
            }
            const std::vector<MaterialIdentity> sourceStamps = stampSources(sources);
            MaterialStamps result;
            result.reserve(names.size());
            for (const auto& [name, source] : names)
                result.emplace_back(name, sourceStamps[source]);
            return result;
        }
        catch (const std::runtime_error&)
        {
            return std::nullopt;
        }
    }

    std::optional<MaterialIdentity> materialIdentity(const MaterialStamps& stamps,
        const std::filesystem::path& shaderDirectory, const Shader::ShaderManager::DefineMap& globals,
        Shader::SpirvTarget target, const Vulkan::VulkanCaps& caps, std::string_view configuration)
    {
        try
        {
            MaterialIdentity result{ 0, 0 };
            const auto add = [&]<class T>(const T& value) {
                Misc::hashCombine(result[0], value);
                Misc::hashCombine(result[1], result[0]);
            };
            add(sVersion);
            add(Version::getVersion());
            add(Version::getCommitHash());
            add(Version::getTagHash());
            add(Shader::getSpirvCompilerVersion());
            add(configuration);
            add(globals.size());
            for (const auto& [name, value] : globals)
            {
                add(name);
                add(value);
            }
            add(static_cast<unsigned>(target));
            std::apply([&](const auto&... values) { (add(values), ...); },
                std::tie(caps.mEntry, caps.mSet1Capacity, caps.mPushConstants, caps.mDynamicRendering,
                    caps.mPushDescriptor, caps.mLocalRead, caps.mVertexDivisor, caps.mMaintenance5,
                    caps.mDrawIndirectCount, caps.mCountedDraws, caps.mFillModeNonSolid, caps.mSampleRateShading,
                    caps.mDepthClamp, caps.mLayerAtomics, caps.mPostDepthCoverage, caps.mHelperDemote,
                    caps.mFragmentSubgroups, caps.mPipelineLibrary, caps.mDiscrete, caps.mSampleCounts,
                    caps.mStencilSampleCounts, caps.mSamples, caps.mPortabilitySubset, caps.mImageViewSwizzle,
                    caps.mConstantAlphaBlend, caps.mSeparateStencilMask, caps.mPointPolygons));
            add(std::string_view("vfs"));
            add(stamps.size());
            for (const auto& [name, stamp] : stamps)
            {
                add(name);
                add(stamp[0]);
                add(stamp[1]);
            }
            add(std::string_view("shaders"));
            std::vector<std::filesystem::path> shaders;
            for (auto it = std::filesystem::recursive_directory_iterator(
                     shaderDirectory, std::filesystem::directory_options::follow_directory_symlink);
                 it != std::filesystem::recursive_directory_iterator{}; ++it)
            {
                if (it.depth() > 32 || shaders.size() >= sMaxShaderFiles)
                    return std::nullopt;
                if (it->is_regular_file())
                    shaders.push_back(it->path());
            }
            std::sort(shaders.begin(), shaders.end());
            for (const auto& shader : shaders)
            {
                if (std::filesystem::file_size(shader) > sMaxBytes)
                    return std::nullopt;
                const std::string name = shader.lexically_relative(shaderDirectory).generic_string();
                std::ifstream stream(shader, std::ios::binary);
                if (!stream)
                    return std::nullopt;
                const auto hash = Files::getHash(name, stream);
                add(name);
                add(hash[0]);
                add(hash[1]);
            }
            return result;
        }
        catch (const std::runtime_error&)
        {
            return std::nullopt;
        }
    }
} // namespace MWRender::Clockwork
