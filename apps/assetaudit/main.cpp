#include <algorithm>
#include <array>
#include <chrono>
#include <csignal>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <stringapiset.h>
#endif

#include <boost/program_options.hpp>
#include <osg/Node>
#include <osgDB/Registry>

#include "sha256.hpp"
#include <components/bgsm/file.hpp>
#include <components/debug/debuglog.hpp>
#include <components/diagnostics/json.hpp>
#include <components/esm3/esmreader.hpp>
#include <components/files/configurationmanager.hpp>
#include <components/files/conversion.hpp>
#include <components/misc/pathhelpers.hpp>
#include <components/misc/resourcehelpers.hpp>
#include <components/misc/strings/algorithm.hpp>
#include <components/nif/niffile.hpp>
#include <components/nif/property.hpp>
#include <components/nif/texture.hpp>
#include <components/nifosg/nifloader.hpp>
#include <components/resource/bgsmfilemanager.hpp>
#include <components/resource/imagemanager.hpp>
#include <components/resource/niffilemanager.hpp>
#include <components/resource/sceneloader.hpp>
#include <components/sceneutil/keyframe.hpp>
#include <components/toutf8/toutf8.hpp>
#include <components/version/version.hpp>
#include <components/vfs/archive.hpp>
#include <components/vfs/bsaarchive.hpp>
#include <components/vfs/file.hpp>
#include <components/vfs/filesystemarchive.hpp>
#include <components/vfs/manager.hpp>
#include <components/vfs/recursivedirectoryiterator.hpp>

#include "usage.hpp"

namespace
{
    namespace fs = std::filesystem;
    namespace bpo = boost::program_options;
    using Strings = std::vector<std::string>;
    using Diagnostics::Json;
    using Path = VFS::Path::Normalized;
    volatile std::sig_atomic_t cancelled = 0;
    void cancel(int)
    {
        cancelled = 1;
    }
    std::string utf8(const fs::path& p)
    {
        return Files::pathToUnicodeString(p);
    }
    std::string escaped(std::string_view s)
    {
        std::string result;
        for (char c : s)
            switch (c)
            {
                case '&':
                    result += "&amp;";
                    break;
                case '<':
                    result += "&lt;";
                    break;
                case '>':
                    result += "&gt;";
                    break;
                case '"':
                    result += "&quot;";
                    break;
                case '\'':
                    result += "&#39;";
                    break;
                default:
                    result += c;
            }
        return result;
    }
    std::string timestamp()
    {
        const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
        const auto tm = *std::localtime(&now);
        std::ostringstream out;
        out << std::put_time(&tm, "%Y%m%d-%H%M%S");
        return out.str();
    }
    bool inside(const fs::path& path, const fs::path& directory)
    {
        const auto canonicalPath = fs::weakly_canonical(path);
        const auto canonicalDirectory = fs::weakly_canonical(directory);
        auto part = canonicalPath.begin();
        for (const auto& basePart : canonicalDirectory)
        {
            if (basePart.empty())
                continue;
            if (part == canonicalPath.end())
                return false;
#ifdef _WIN32
            const auto& left = part->native();
            const auto& right = basePart.native();
            if (CompareStringOrdinal(
                    left.c_str(), static_cast<int>(left.size()), right.c_str(), static_cast<int>(right.size()), TRUE)
                != CSTR_EQUAL)
                return false;
#else
            if (*part != basePart)
                return false;
#endif
            ++part;
        }
        return true;
    }
    void writeFile(const fs::path& path, std::string_view text)
    {
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        file.exceptions(std::ios::badbit | std::ios::failbit);
        file.write(text.data(), static_cast<std::streamsize>(text.size()));
        file.flush();
    }
    // Bound a single malformed asset's diagnostics. The raw count and truncation
    // are recorded; suppressed text is never presented as a clean decode.
    struct CaptureBuffer final : std::streambuf
    {
        std::string text;
        std::size_t bytes = 0;
        bool error = false;
        std::streamsize xsputn(const char* s, std::streamsize n) override
        {
            bytes += static_cast<std::size_t>(n);
            error = error || std::string_view(s, static_cast<std::size_t>(n)).find('\1') != std::string_view::npos;
            if (text.size() < 65536)
                text.append(s, std::min<std::size_t>(static_cast<std::size_t>(n), 65536 - text.size()));
            return n;
        }
        int overflow(int c) override
        {
            if (c != traits_type::eof())
            {
                const char ch = static_cast<char>(c);
                xsputn(&ch, 1);
            }
            return traits_type::not_eof(c);
        }
    };
    struct Capture
    {
        CaptureBuffer buffer;
        std::streambuf* out = std::cout.rdbuf(&buffer);
        std::streambuf* err = std::cerr.rdbuf(&buffer);
        ~Capture()
        {
            std::cout.rdbuf(out);
            std::cerr.rdbuf(err);
        }
    };
    std::string readableDiagnostics(std::string_view raw)
    {
        std::string result;
        for (unsigned char c : raw)
        {
            if (c == 1)
                result += "[error] ";
            else if (c == 2)
                result += "[warning] ";
            else if (c >= 32 || c == '\n' || c == '\r' || c == '\t')
                result += c;
        }
        return result;
    }
    struct UnsupportedLoader : std::runtime_error
    {
        using std::runtime_error::runtime_error;
    };
    struct Source
    {
        std::string kind, path;
    };
    struct Edge
    {
        std::string parent, declared, role;
    };
    struct Request
    {
        std::string plugin, source, record, id, field, declared, asset, key;
        std::uint64_t offset = 0;
        bool deleted = false;
        std::size_t sequence = 0;
    };
    struct Issue
    {
        std::string severity, code, asset, detail;
        std::size_t diagnosticBytes = 0;
    };
    struct Context
    {
        std::string group, kind, source, record, id, field, declared, status;
        std::uint64_t offset = 0;
        Strings chain;
    };
    Json sourceJson(const Source& source)
    {
        Json j;
        j.beginObject().pair("kind", source.kind).pair("path", source.path).endObject();
        return j;
    }
    struct Audit
    {
        VFS::Manager vfs;
        ToUTF8::Utf8Encoder encoder;
        Resource::ImageManager images{ &vfs, 0, false };
        Resource::BgsmFileManager materials{ &vfs, 0 };
        Resource::NifFileManager nifs{ &vfs, &encoder.getStatelessEncoder() };
        std::map<std::string, std::string> hashes, inputHashes;
        std::map<std::string, Strings> physicalSources;
        std::map<std::string, std::size_t> byteReadExtensions, recordTypes;
        std::vector<Source> sources;
        std::map<std::string, std::vector<std::size_t>> providers;
        std::map<std::string, std::vector<Edge>> incoming;
        std::map<std::string, std::vector<Request>> requests;
        std::map<std::string, std::size_t> winners;
        std::vector<Issue> issues;
        std::set<std::tuple<std::string, std::string, std::string>> issueKeys;
        Strings plugins, configPaths;
        std::map<std::string, std::size_t> counts;
        fs::path output;
        std::ofstream inventory, journal;
        std::string phase = "configuration";
        bool incomplete = false;
        std::size_t nextRecord = 0;
        std::size_t limit = 0;
        bool targeted = false, fingerprintOnly = false;
        std::set<std::string> targets;
        std::string indexSha256;
        std::unique_ptr<AssetAudit::Usage> usage;
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        std::chrono::steady_clock::time_point lastProgress = start;

        explicit Audit(std::string_view encoding)
            : encoder(ToUTF8::calculateEncoding(encoding))
        {
        }
        void issue(std::string severity, std::string code, std::string asset, std::string detail,
            std::size_t diagnosticBytes = 0)
        {
            if (!issueKeys.emplace(code, asset, detail).second)
                return;
            issues.push_back(
                { std::move(severity), std::move(code), std::move(asset), std::move(detail), diagnosticBytes });
            const auto& i = issues.back();
            Json j;
            j.beginObject()
                .pair("severity", i.severity)
                .pair("code", i.code)
                .pair("asset", i.asset)
                .pair("detail", i.detail)
                .key("diagnostic_bytes")
                .integer(static_cast<std::uint64_t>(i.diagnosticBytes))
                .endObject();
            if (journal.is_open())
            {
                journal << j.text() << '\n';
                journal.flush();
            }
        }
        std::string provider(std::string_view asset) const
        {
            auto it = providers.find(std::string(asset));
            return it == providers.end() || it->second.empty() ? "" : sources[it->second.back()].path;
        }
        void progress(bool force = false)
        {
            const auto now = std::chrono::steady_clock::now();
            if (!force && now - lastProgress < std::chrono::seconds(1))
                return;
            lastProgress = now;
            Json j;
            j.beginObject()
                .pair("phase", phase)
                .pair("cancel_requested", cancelled != 0)
                .key("elapsed_seconds")
                .value(std::chrono::duration<double>(now - start).count())
                .key("counts")
                .beginObject();
            for (const auto& [name, count] : counts)
                j.key(name).integer(static_cast<std::uint64_t>(count));
            j.endObject().key("issues").integer(static_cast<std::uint64_t>(issues.size())).endObject();
            // progress.json is advisory. Exact findings are append-only in the journal.
            writeFile(output / "progress.json", j.text() + "\n");
            std::cout << "[" << phase << "] assets " << counts["assets_finished"] << "/" << providers.size()
                      << ", records " << counts["plugin_records"] << ", issues " << issues.size() << ", "
                      << static_cast<unsigned long long>(std::chrono::duration<double>(now - start).count())
                      << " seconds\n"
                      << std::flush;
        }
        void hashInput(const fs::path& path)
        {
            std::ifstream stream(path, std::ios::binary);
            if (!stream)
                throw std::runtime_error("Cannot read input: " + utf8(path));
            AssetAudit::Sha256 hash;
            std::array<char, 65536> buffer;
            while (stream)
            {
                stream.read(buffer.data(), buffer.size());
                hash.update({ buffer.data(), static_cast<std::size_t>(stream.gcount()) });
            }
            if (stream.bad() || !stream.eof())
                throw std::runtime_error("Could not finish hashing input: " + utf8(path));
            inputHashes[utf8(path)] = hash.finish();
        }
        void addArchive(std::unique_ptr<VFS::Archive> archive, Source source)
        {
            VFS::FileMap index;
            archive->listResources(index);
            const auto number = sources.size();
            for (const auto& [name, file] : index)
            {
                providers[std::string(name.value())].push_back(number);
                physicalSources[std::string(name.value())].push_back(utf8(file->getSourcePath()));
            }
            sources.push_back(std::move(source));
            vfs.addArchive(std::move(archive));
        }
        template <class Factory>
        void indexSource(Source source, Factory factory)
        {
            std::string diagnostics, failure;
            std::size_t diagnosticBytes = 0;
            bool diagnosticError = false;
            {
                Capture capture;
                try
                {
                    addArchive(factory(), source);
                }
                catch (const std::exception& e)
                {
                    failure = e.what();
                }
                diagnostics = readableDiagnostics(capture.buffer.text);
                diagnosticBytes = capture.buffer.bytes;
                diagnosticError = capture.buffer.error;
            }
            if (!failure.empty())
                throw std::runtime_error(failure + (diagnostics.empty() ? "" : "\n" + diagnostics));
            if (!diagnostics.empty())
            {
                if (diagnosticError)
                    incomplete = true;
                issue(diagnosticError ? "error" : "warning", "source_index_diagnostic", source.path, diagnostics,
                    diagnosticBytes);
            }
        }
        void dependency(const std::string& parent, std::string declared, std::string role, std::string target)
        {
            if (declared.empty())
                return;
            auto& edges = incoming[target];
            if (std::none_of(edges.begin(), edges.end(),
                    [&](const auto& e) { return e.parent == parent && e.declared == declared && e.role == role; }))
                edges.push_back({ parent, std::move(declared), std::move(role) });
            if (!vfs.exists(Path(target)))
                issue("error", "missing_asset", target, "Requested asset is absent from the effective VFS.");
        }
        void texture(const std::string& parent, const std::string& declared, std::string role)
        {
            if (!declared.empty())
                dependency(parent, declared, std::move(role),
                    std::string(Misc::ResourceHelpers::correctTexturePath(Path(declared), vfs).value()));
        }
        void materialDependencies(const std::string& asset, const Bgsm::MaterialFile& material)
        {
            if (auto* m = dynamic_cast<const Bgsm::BGSMFile*>(&material))
            {
                for (const auto* path : { &m->mDiffuseMap, &m->mNormalMap, &m->mSmoothSpecMap, &m->mGrayscaleMap,
                         &m->mGlowMap, &m->mWrinkleMap, &m->mSpecularMap, &m->mLightingMap, &m->mFlowMap,
                         &m->mDistanceFieldAlphaMap, &m->mEnvMap, &m->mInnerLayerMap, &m->mDisplacementMap })
                    texture(asset, *path, "BGSM declared texture");
                if (!m->mRootMaterialPath.empty())
                    dependency(asset, m->mRootMaterialPath, "BGSM root material",
                        std::string(
                            Misc::ResourceHelpers::correctMaterialPath(Path(m->mRootMaterialPath), vfs).value()));
            }
            if (auto* m = dynamic_cast<const Bgsm::BGEMFile*>(&material))
                for (const auto* path :
                    { &m->mBaseMap, &m->mGrayscaleMap, &m->mEnvMap, &m->mNormalMap, &m->mEnvMapMask, &m->mSpecularMap,
                        &m->mLightingMap, &m->mGlowMap, &m->mGlassRoughnessScratchMap, &m->mGlassDirtOverlayMap })
                    texture(asset, *path, "BGEM declared texture");
        }
        void nifDependencies(const std::string& asset, const Nif::NIFFile& file)
        {
            for (std::size_t n = 0; n < file.mRecords.size(); ++n)
            {
                const auto* r = file.mRecords[n].get();
                const std::string role = "NIF block " + std::to_string(n);
                if (auto* t = dynamic_cast<const Nif::NiSourceTexture*>(r); t && t->mExternal)
                    texture(asset, t->mFile, role + " NiSourceTexture");
                if (auto* t = dynamic_cast<const Nif::BSShaderTextureSet*>(r))
                    for (std::size_t slot = 0; slot < t->mTextures.size(); ++slot)
                        texture(asset, t->mTextures[slot], role + " texture slot " + std::to_string(slot));
                if (const auto* t = dynamic_cast<const Nif::BSShaderProperty*>(r); t && !t->mName.empty()
                    && (Misc::StringUtils::ciEndsWith(t->mName, ".bgsm")
                        || Misc::StringUtils::ciEndsWith(t->mName, ".bgem")))
                    dependency(asset, t->mName, role + " named material",
                        std::string(Misc::ResourceHelpers::correctMaterialPath(Path(t->mName), vfs).value()));
                if (auto* t = dynamic_cast<const Nif::BSEffectShaderProperty*>(r))
                    for (const auto* path : { &t->mSourceTexture, &t->mGreyscaleTexture, &t->mEnvMapTexture,
                             &t->mNormalTexture, &t->mEnvMaskTexture, &t->mReflectanceTexture, &t->mLightingTexture,
                             &t->mEmitGradientTexture })
                        texture(asset, *path, role + " effect texture");
                if (auto* t = dynamic_cast<const Nif::BSShaderNoLightingProperty*>(r))
                    texture(asset, t->mFilename, role);
                if (auto* t = dynamic_cast<const Nif::SkyShaderProperty*>(r))
                    texture(asset, t->mFilename, role);
                if (auto* t = dynamic_cast<const Nif::TallGrassShaderProperty*>(r))
                    texture(asset, t->mFilename, role);
                if (auto* t = dynamic_cast<const Nif::TileShaderProperty*>(r))
                    texture(asset, t->mFilename, role);
                if (auto* t = dynamic_cast<const Nif::BSSkyShaderProperty*>(r))
                    texture(asset, t->mFilename, role);
            }
        }
        void plugin(const std::string& name, const Files::Collections& collections, bool groundcover = false)
        {
            plugins.push_back(name);
            ++counts["configured_content_files"];
            fs::path source;
            try
            {
                source = collections.getPath(name);
            }
            catch (const std::exception& e)
            {
                incomplete = true;
                issue("error", "missing_plugin", name, e.what());
                return;
            }
            try
            {
                hashInput(source);
            }
            catch (const std::exception& e)
            {
                incomplete = true;
                issue("error", "input_read_failed", name, e.what());
                return;
            }
            if (usage) usage->plugin(source, name, groundcover);
            const std::string extension = Misc::StringUtils::lowerCase(utf8(source.extension()));
            if (extension == ".omwscripts")
            {
                ++counts["script_manifests_not_executed"];
                return;
            }
            try
            {
                {
                    std::ifstream header(source, std::ios::binary);
                    std::array<char, 4> magic{};
                    header.read(magic.data(), magic.size());
                    if (std::string_view(magic.data(), magic.size()) == "TES4")
                    {
                        incomplete = true;
                        ++counts["unsupported_dependency_plugins"];
                        issue("warning", "unsupported_plugin", name,
                            "ESM4 dependency extraction is not implemented; this plugin was not validated as ESM3.");
                        return;
                    }
                }
                ESM::ESMReader reader;
                reader.setEncoder(&encoder);
                reader.open(source);
                static const std::set<std::string> models = { "ACTI", "ALCH", "APPA", "ARMO", "BODY", "BOOK", "CLOT",
                    "CONT", "CREA", "DOOR", "INGR", "LIGH", "LOCK", "MISC", "NPC_", "PROB", "REPA", "STAT", "WEAP" };
                static const std::set<std::string> icons = { "ALCH", "APPA", "ARMO", "BOOK", "CLOT", "INGR", "LIGH",
                    "LOCK", "MISC", "PROB", "REPA", "WEAP", "BSGN", "MGEF", "SKIL" };
                std::string dialogue;
                while (reader.hasMoreRecs() && !cancelled)
                {
                    const auto offset = reader.getFileOffset();
                    const std::string type = reader.getRecName().toString();
                    reader.getRecHeader();
                    if (reader.getRecordFlags() & ESM::FLAG_Ignored) { reader.skipRecord(); continue; }
                    const std::size_t sequence = ++nextRecord;
                    ++counts["plugin_records"];
                    ++recordTypes[type];
                    std::string id;
                    std::optional<std::uint32_t> numericId;
                    bool deleted = false;
                    std::vector<std::pair<std::string, std::string>> refs;
                    while (reader.hasMoreSubs())
                    {
                        reader.getSubName();
                        const std::string sub = reader.retSubName().toString();
                        const bool idField
                            = (sub == "NAME" && type != "CELL" && type != "INFO") || (type == "INFO" && sub == "INAM");
                        const bool assetField = (sub == "MODL" && models.count(type))
                            || (sub == "ITEX" && icons.count(type)) || (type == "LTEX" && sub == "DATA")
                            || (type == "SOUN" && sub == "FNAM") || (type == "INFO" && sub == "SNAM")
                            || (type == "BSGN" && sub == "TNAM") || (type == "MGEF" && sub == "PTEX");
                        if (((type == "MGEF" || type == "SKIL") && sub == "INDX") || (type == "LTEX" && sub == "INTV"))
                        {
                            std::uint32_t value;
                            reader.getHT(value);
                            numericId = value;
                        }
                        else if (idField || assetField)
                        {
                            if (idField)
                                id = type == "DIAL" ? reader.getHString() : reader.getRefId().toString();
                            else
                            {
                                auto value = reader.getHString();
                                if (!value.empty())
                                    refs.emplace_back(sub, std::move(value));
                            }
                        }
                        else
                        {
                            if (sub == "DELE")
                                deleted = true;
                            reader.skipHSub();
                        }
                    }
                    if (type == "DIAL")
                        dialogue = id;
                    // LTEX indices are local to their source plugin. INFO identity
                    // also includes its parent DIAL, never just an arbitrary string.
                    std::string key = type + ":" + Misc::StringUtils::lowerCase(id);
                    if (numericId)
                        key = type + ":" + std::to_string(*numericId);
                    if (type == "LTEX")
                        key = utf8(source) + ":" + key;
                    if (type == "INFO")
                        key = "DIAL:" + Misc::StringUtils::lowerCase(dialogue) + ":" + key;
                    if (id.empty() && !numericId)
                        key = utf8(source) + ":" + std::to_string(offset);
                    if (id.empty() && numericId)
                        id = std::to_string(*numericId);
                    if (groundcover)
                        key = "groundcover:" + key;
                    winners[key] = sequence;
                    if (!refs.empty())
                    {
                        ++counts["records_with_explicit_asset_fields"];
                        if (id.empty())
                        {
                            incomplete = true;
                            issue("error", "unresolved_record_identity", name,
                                "Resource declarations in " + type + " at offset " + std::to_string(offset)
                                    + " have no extracted record identity.");
                        }
                    }
                    for (const auto& [field, declared] : refs)
                    {
                        Path asset;
                        if (field == "MODL")
                        {
                            asset = Misc::ResourceHelpers::correctMeshPath(Path(declared));
                            if (type == "NPC_" || type == "CREA")
                                asset = Misc::ResourceHelpers::correctActorModelPath(asset, &vfs);
                        }
                        else if (field == "ITEX")
                            asset = Misc::ResourceHelpers::correctIconPath(Path(declared), vfs);
                        else if (type == "LTEX" || field == "PTEX")
                            asset = Misc::ResourceHelpers::correctTexturePath(Path(declared), vfs);
                        else if (type == "BSGN")
                            asset = Misc::ResourceHelpers::correctTexturePath(Path(declared), vfs);
                        else
                            asset = Misc::ResourceHelpers::correctSoundPath(
                                Misc::ResourceHelpers::correctSoundPath(Path(declared)), vfs);
                        const std::string path(asset.value());
                        requests[path].push_back({ name, utf8(source), type, id, field, declared, path, key,
                            static_cast<std::uint64_t>(offset), deleted, sequence });
                        if (!deleted && !vfs.exists(asset))
                            issue("error", "missing_asset", path, "Requested asset is absent from the effective VFS.");
                    }
                    progress();
                }
                ++counts["plugins_parsed"];
            }
            catch (const std::exception& e)
            {
                incomplete = true;
                issue("error", "plugin_parse_failed", name, e.what());
            }
        }
        void scan(const std::string& asset)
        {
            const Path path(asset);
            Json current;
            current.beginObject()
                .pair("asset", asset)
                .pair("provider", provider(asset))
                .pair("status", "loading; consult assets.jsonl for completion")
                .endObject();
            writeFile(output / "current-asset.json", current.text() + "\n");
            const std::string ext(Misc::getFileExtension(asset));
            static const std::set<std::string> meshes = { "nif", "kf", "bto", "btr", "rdt", "psa" };
            static const std::set<std::string> imageTypes
                = { "dds", "tga", "targa", "png", "jpg", "jpeg", "bmp", "ktx", "ktx2" };
            std::string check = "read_bytes", result = "pass", failure;
            std::uint64_t byteCount = 0;
            AssetAudit::Sha256 hasher;
            std::set<Path> dependencies;
            std::string diagnostics;
            std::size_t diagnosticBytes = 0;
            bool diagnosticError = false;
            std::optional<Json> imageMetadata;
            {
                Capture capture;
                try
                {
                    // All winners are actually read; not just stat'ed or enumerated.
                    auto stream = vfs.get(path);
                    std::array<char, 65536> buffer;
                    while (*stream && !cancelled)
                    {
                        stream->read(buffer.data(), buffer.size());
                        byteCount += static_cast<std::uint64_t>(stream->gcount());
                        hasher.update({ buffer.data(), static_cast<std::size_t>(stream->gcount()) });
                    }
                    if (stream->bad() || (!stream->eof() && stream->fail()))
                        throw std::runtime_error("File read did not finish at EOF.");
                    if (!cancelled)
                        hashes[asset] = hasher.finish();
                    if (cancelled)
                        result = "cancelled";
                    else if (fingerprintOnly)
                        check = "sha256_only_not_validated";
                    else if (meshes.count(ext))
                    {
                        check = "native_nif_parse_and_scene";
                        Nif::NIFFile file(path);
                        Nif::Reader reader(file, &encoder.getStatelessEncoder());
                        reader.parse(vfs.get(path));
                        nifDependencies(asset, file);
                        VFS::FileDependencies touched(vfs);
                        if (ext == "kf")
                        {
                            SceneUtil::KeyframeHolder controllers;
                            NifOsg::Loader::loadKf(Nif::FileView(file), controllers);
                        }
                        else
                        {
                            auto node = NifOsg::Loader::load(Nif::FileView(file), &images, &materials);
                            if (!node)
                                throw std::runtime_error("Native NIF loader returned no scene graph.");
                        }
                        dependencies = touched.mPaths;
                        if (!touched.mComplete)
                        {
                            incomplete = true;
                            issue("warning", "dependency_capture_incomplete", asset,
                                "Native loader marked its dependency capture incomplete.");
                        }
                    }
                    else if (ext == "osg" || ext == "osgt" || ext == "osgb" || ext == "osgx" || ext == "osg2"
                        || ext == "dae" || ext == "obj")
                    {
                        check = "native_scene_decode";
                        if (!osgDB::Registry::instance()->getReaderWriterForExtension(ext))
                            throw UnsupportedLoader("No native scene loader is installed for extension: " + ext);
                        VFS::FileDependencies touched(vfs);
                        auto node = Resource::load(path, &vfs, &images, &nifs, &materials);
                        if (!node)
                            throw std::runtime_error("Native scene loader returned no node.");
                        dependencies = touched.mPaths;
                        if (!touched.mComplete)
                        {
                            incomplete = true;
                            issue("warning", "dependency_capture_incomplete", asset,
                                "Native loader marked its dependency capture incomplete.");
                        }
                    }
                    else if (imageTypes.count(ext))
                    {
                        check = "native_image_load";
                        const auto readerExtension = ext == "targa" ? "tga" : ext;
                        if (!osgDB::Registry::instance()->getReaderWriterForExtension(readerExtension))
                            throw UnsupportedLoader(
                                "No native image loader is installed for extension: " + readerExtension);
                        const auto image = images.getImage(path);
                        if (image == images.getWarningImage())
                            throw std::runtime_error("Native ImageManager returned its error image.");
                        if (!image || !image->data() || image->s() <= 0 || image->t() <= 0)
                            throw std::runtime_error("Image has no native pixel storage or valid dimensions.");
                        imageMetadata.emplace();
                        imageMetadata->beginObject()
                            .pair("compressed_storage", image->isCompressed())
                            .key("width")
                            .integer(static_cast<std::uint64_t>(image->s()))
                            .key("height")
                            .integer(static_cast<std::uint64_t>(image->t()))
                            .key("depth")
                            .integer(static_cast<std::uint64_t>(image->r()))
                            .key("mip_levels")
                            .integer(static_cast<std::uint64_t>(image->getNumMipmapLevels()))
                            .key("internal_format")
                            .integer(static_cast<std::uint64_t>(image->getInternalTextureFormat()))
                            .key("pixel_format")
                            .integer(static_cast<std::uint64_t>(image->getPixelFormat()))
                            .key("data_type")
                            .integer(static_cast<std::uint64_t>(image->getDataType()))
                            .key("storage_bytes")
                            .integer(static_cast<std::uint64_t>(image->getTotalSizeInBytesIncludingMipmaps()))
                            .pair("gpu_validated", false)
                            .pair("compressed_texels_decompressed", false)
                            .endObject();
                        if (ext == "dds")
                        {
                            // OSG can silently retain only the base image after a short mip read.
                            // Preserve its native load, but reject losing declared mip levels.
                            std::array<unsigned char, 32> header{};
                            auto input = vfs.get(path);
                            input->read(reinterpret_cast<char*>(header.data()), header.size());
                            if (input->gcount() != static_cast<std::streamsize>(header.size()))
                                throw std::runtime_error("DDS header is truncated.");
                            const auto word = [&](std::size_t offset) {
                                return std::uint32_t(header[offset]) | (std::uint32_t(header[offset + 1]) << 8)
                                    | (std::uint32_t(header[offset + 2]) << 16)
                                    | (std::uint32_t(header[offset + 3]) << 24);
                            };
                            if ((word(8) & 0x20000) != 0 && word(28) > image->getNumMipmapLevels())
                                throw std::runtime_error("DDS declares " + std::to_string(word(28))
                                    + " mip levels, but the native loader retained only "
                                    + std::to_string(image->getNumMipmapLevels())
                                    + "; mip payload is truncated or unsupported.");
                        }
                        if (image->isCompressed())
                            ++counts["images_loaded_as_compressed_storage"];
                    }
                    else if (ext == "bgsm" || ext == "bgem")
                    {
                        check = "native_material_parse";
                        const auto material = Bgsm::parse(vfs.get(path));
                        if (!material)
                            throw std::runtime_error("Native material loader returned no material.");
                        materialDependencies(asset, *material);
                    }
                    else
                    {
                        result = "read_only";
                        ++counts["byte_read_only"];
                        ++byteReadExtensions[ext.empty() ? "(no extension)" : ext];
                    }
                }
                catch (const UnsupportedLoader& e)
                {
                    result = "unsupported";
                    incomplete = true;
                    ++counts["unsupported_native_loaders"];
                    issue("warning", "unsupported_native_loader", asset, e.what());
                }
                catch (const std::exception& e)
                {
                    result = "failed";
                    failure = e.what();
                }
                diagnostics = readableDiagnostics(capture.buffer.text);
                diagnosticBytes = capture.buffer.bytes;
                diagnosticError = capture.buffer.error;
            }
            // A model may have loaded a fallback image. Scan each touched target
            // separately; the dependency stays attached to its original requester.
            for (const auto& dependencyPath : dependencies)
            {
                const std::string target(dependencyPath.value());
                if (target != asset && vfs.exists(dependencyPath))
                    dependency(asset, target, "native loader access", target);
            }
            if (!failure.empty())
                issue("error", "asset_load_failed", asset, failure + (!diagnostics.empty() ? "\n" + diagnostics : ""),
                    diagnosticBytes);
            else if (!diagnostics.empty())
            {
                const bool error = diagnosticError;
                issue(error ? "error" : "warning", error ? "native_loader_error" : "native_loader_diagnostic", asset,
                    diagnostics, diagnosticBytes);
                if (error)
                    result = "failed";
            }
            images.clearCache();
            materials.clearCache();
            nifs.clearCache();
            ++counts[check];
            ++counts["assets_attempted"];
            if (result == "cancelled")
                ++counts["assets_cancelled"];
            else
                ++counts["assets_finished"];
            counts["bytes_read"] += static_cast<std::size_t>(byteCount);
            if (result == "failed")
                ++counts["asset_load_failures"];
            Json j;
            j.beginObject()
                .pair("asset", asset)
                .pair("provider", provider(asset))
                .pair("check", check)
                .pair("result", result)
                .key("bytes_read")
                .integer(byteCount)
                .key("sha256");
            if (auto hash = hashes.find(asset); hash != hashes.end())
                j.value(hash->second);
            else
                j.raw("null");
            j.key("image");
            if (imageMetadata)
                j.raw(imageMetadata->text());
            else
                j.raw("null");
            j.key("providers_low_to_high").beginArray();
            const auto& assetProviders = providers.at(asset);
            for (std::size_t i = 0; i < assetProviders.size(); ++i)
            {
                const auto& source = sources[assetProviders[i]];
                j.beginObject()
                    .pair("kind", source.kind)
                    .pair("path", source.path)
                    .pair("physical_path", physicalSources.at(asset)[i])
                    .endObject();
            }
            j.endArray().endObject();
            inventory << j.text() << '\n';
            inventory.flush();
        }
        std::string declarationStatus(const Request& request) const
        {
            if (request.deleted)
                return "deleted declaration";
            if (request.id.empty())
                return "unresolved record identity";
            const auto winner = winners.find(request.key);
            if (winner != winners.end() && winner->second != request.sequence)
                return "overridden declaration";
            return cancelled || incomplete ? "highest scanned declaration; scan incomplete"
                                           : "winning explicit declaration";
        }
        std::vector<Context> contexts(const Issue& issue) const
        {
            std::vector<Context> result;
            std::deque<std::pair<std::string, Strings>> queue;
            std::set<std::string> visited;
            queue.push_back({ issue.asset, { issue.asset } });
            while (!queue.empty())
            {
                auto [asset, chain] = std::move(queue.front());
                queue.pop_front();
                if (!visited.insert(asset).second)
                    continue;
                if (auto r = requests.find(asset); r != requests.end())
                    for (const auto& request : r->second)
                    {
                        const std::string status = declarationStatus(request);
                        auto route = chain;
                        route.insert(route.begin(), request.plugin + ":" + request.record + ":" + request.id);
                        result.push_back({ request.plugin, "plugin", request.source, request.record, request.id,
                            request.field, request.declared, status, request.offset, std::move(route) });
                    }
                if (auto parents = incoming.find(asset); parents != incoming.end())
                    for (const auto& edge : parents->second)
                    {
                        auto route = chain;
                        route.insert(route.begin(), edge.parent);
                        const std::string source = provider(edge.parent);
                        result.push_back({ source.empty() ? "Unresolved asset source" : source, "asset provider",
                            source, "", edge.parent, edge.role, edge.declared, "declared or loader-observed dependency",
                            0, route });
                        queue.push_back({ edge.parent, std::move(route) });
                    }
            }
            if (result.empty())
            {
                const auto source = provider(issue.asset);
                result.push_back({ source.empty() ? "Configuration / unresolved source" : source,
                    source.empty() ? "configuration" : "asset provider", source, "", issue.asset, "", "",
                    source.empty()
                        ? "configuration or scan-coverage issue; no resolved asset provider"
                        : "requesting plugin unknown; winning VFS asset with no extracted plugin declaration",
                    0, { issue.asset } });
            }
            std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) {
                return std::tie(a.group, a.source, a.record, a.id, a.offset, a.field, a.declared, a.chain)
                    < std::tie(b.group, b.source, b.record, b.id, b.offset, b.field, b.declared, b.chain);
            });
            result.erase(
                std::unique(result.begin(), result.end(),
                    [](const auto& a, const auto& b) {
                        return std::tie(a.group, a.source, a.record, a.id, a.offset, a.field, a.declared, a.chain)
                            == std::tie(b.group, b.source, b.record, b.id, b.offset, b.field, b.declared, b.chain);
                    }),
                result.end());
            return result;
        }
        void finish()
        {
            counts["assets_not_finished"] = (targeted ? counts["selected_existing_assets"] : providers.size()) - counts["assets_finished"];
            counts["error_findings"]
                = std::count_if(issues.begin(), issues.end(), [](const auto& i) { return i.severity == "error"; });
            counts["warning_findings"] = issues.size() - counts["error_findings"];
            phase = cancelled ? "cancelled" : incomplete ? "incomplete" : "complete";
            progress(true);
            inventory.flush();
            journal.flush();
            Json j;
            j.beginObject()
                .pair("schema", "openmw-asset-audit-1")
                .pair("targeted", targeted).pair("fingerprint_only", fingerprintOnly).pair("vfs_index_sha256", indexSha256)
                .pair("version", Version::getOpenmwVersionDescription())
                .pair("status", phase)
                .pair("scan_complete", !cancelled && !incomplete)
                .pair("coverage", fingerprintOnly ? "Fingerprint pass only: selected file contents are hashed; no asset is natively decoded or validated." : targeted ? "Only selected asset paths are natively checked. Other winning VFS files are indexed but their payloads are not read or validated." :
                    "Declared scope reads winning configured VFS files and runs native NIF/KF scene, image and "
                    "BGSM/BGEM loaders. "
                    "Compressed images retain compressed storage; no texel decompression is claimed. Explicit ESM3 "
                    "resource fields and native model dependencies are checked. No gameplay, GPU or dynamic script "
                    "path validation.")
                .pair("declaration_policy",
                    "Extracted resource declarations from active plugins are retained; later overrides and deleted "
                    "declarations are "
                    "labelled. All NIF declared texture slots are checked, including potentially unused blocks. "
                    "Shadowed asset copies are inventoried, not decoded.")
                .pair("dependency_coverage",
                    "NIF/material declared paths and successful native accesses have structured edges. Missing non-NIF "
                    "image requests can appear only in diagnostics on the requesting model; failed optional existence "
                    "probes are not treated as required dependencies.")
                .pair("graph_policy",
                    "Every direct dependency and every upstream requester is retained. Requester display chains use "
                    "the first reverse path per graph node; alternate edges are retained in dependency_edges.")
                .key("counts")
                .beginObject();
            for (const auto& [name, count] : counts)
                j.key(name).integer(static_cast<std::uint64_t>(count));
            j.endObject().key("byte_read_only_extensions").beginObject();
            for (const auto& [extension, count] : byteReadExtensions)
                j.key(extension).integer(static_cast<std::uint64_t>(count));
            j.endObject().key("plugin_record_types").beginObject();
            for (const auto& [type, count] : recordTypes)
                j.key(type).integer(static_cast<std::uint64_t>(count));
            j.endObject()
                .key("winning_assets")
                .integer(static_cast<std::uint64_t>(providers.size()))
                .key("config_paths")
                .beginArray();
            for (const auto& c : configPaths)
                j.value(c);
            j.endArray().key("plugins").beginArray();
            for (const auto& p : plugins)
                j.value(p);
            j.endArray().key("sources_low_to_high").beginArray();
            for (const auto& s : sources)
                j.raw(sourceJson(s).text());
            j.endArray().key("issues").beginArray();
            std::map<std::string, std::vector<std::pair<std::size_t, Context>>> groups;
            for (std::size_t n = 0; n < issues.size(); ++n)
            {
                const auto& i = issues[n];
                j.beginObject()
                    .key("id")
                    .integer(static_cast<std::uint64_t>(n))
                    .pair("severity", i.severity)
                    .pair("code", i.code)
                    .pair("asset", i.asset)
                    .key("asset_provider");
                if (provider(i.asset).empty())
                    j.raw("null");
                else
                    j.value(provider(i.asset));
                j.key("asset_sha256");
                if (hashes.count(i.asset))
                    j.value(hashes.at(i.asset));
                else
                    j.raw("null");
                j.pair("detail", i.detail)
                    .key("diagnostic_bytes")
                    .integer(static_cast<std::uint64_t>(i.diagnosticBytes))
                    .pair("diagnostic_text_truncated", i.diagnosticBytes > 65536)
                    .key("requesters")
                    .beginArray();
                for (const auto& context : contexts(i))
                {
                    groups[context.group].emplace_back(n, context);
                    j.beginObject()
                        .pair("group", context.group)
                        .pair("kind", context.kind)
                        .pair("source", context.source)
                        .pair("record_type", context.record)
                        .pair("record_id", context.id)
                        .key("record_offset")
                        .integer(context.offset)
                        .pair("field", context.field)
                        .pair("declared_path", context.declared)
                        .pair("status", context.status)
                        .key("source_sha256");
                    if (inputHashes.count(context.source))
                        j.value(inputHashes.at(context.source));
                    else
                        j.raw("null");
                    j.key("chain").beginArray();
                    for (const auto& node : context.chain)
                        j.value(node);
                    j.endArray();
                    j.key("chain_asset_sources").beginArray();
                    for (const auto& node : context.chain)
                    {
                        if (!providers.count(node))
                            continue;
                        j.beginObject().pair("asset", node).pair("provider", provider(node)).key("sha256");
                        if (hashes.count(node))
                            j.value(hashes.at(node));
                        else
                            j.raw("null");
                        j.endObject();
                    }
                    j.endArray().endObject();
                }
                j.endArray().endObject();
            }
            j.endArray().key("dependency_edges").beginArray();
            for (const auto& [target, edges] : incoming)
                for (const auto& edge : edges)
                    j.beginObject()
                        .pair("requester", edge.parent)
                        .pair("declared_path", edge.declared)
                        .pair("role", edge.role)
                        .pair("resolved_path", target)
                        .endObject();
            j.endArray().key("plugin_asset_requests").beginArray();
            for (const auto& [asset, declarations] : requests)
                for (const auto& request : declarations)
                    j.beginObject()
                        .pair("plugin", request.plugin)
                        .pair("source", request.source)
                        .pair("record_type", request.record)
                        .pair("record_id", request.id)
                        .key("record_offset")
                        .integer(request.offset)
                        .pair("field", request.field)
                        .pair("declared_path", request.declared)
                        .pair("resolved_path", asset)
                        .pair("status", declarationStatus(request))
                        .endObject();
            j.endArray().key("input_sha256").beginObject();
            for (const auto& [path, hash] : inputHashes)
                j.pair(path, hash);
            j.endObject().endObject();
            writeFile(output / "report.json", j.text() + "\n");
            std::ostringstream html;
            html << "<!doctype html><html lang=\"en\"><meta charset=\"utf-8\"><meta name=\"viewport\" "
                    "content=\"width=device-width,initial-scale=1\"><title>OpenMW asset audit</title>"
                 << "<style>body{font:16px/1.5 "
                    "system-ui;margin:0;background:#eef1f4;color:#18222b}main{max-width:1180px;margin:auto;padding:"
                    "24px}h1{line-height:1.15}summary{cursor:pointer;font-weight:650;overflow-wrap:anywhere}details{"
                    "background:white;border:1px solid #cad3dc;border-radius:8px;margin:12px "
                    "0;padding:16px}.issue{border-top:1px solid #dde2e7;padding:12px "
                    "0}code,pre{white-space:pre-wrap;overflow-wrap:anywhere}small{color:#52616f}.error{color:#a21820}."
                    "warning{color:#8a5b00}input{box-sizing:border-box;width:100%;padding:12px;font:inherit}table{"
                    "border-collapse:collapse}td,th{padding:6px 15px;text-align:left;border-bottom:1px solid "
                    "#cad3dc}.chain{font-family:monospace;overflow-wrap:anywhere}</style><main>"
                 << "<h1>OpenMW asset audit</h1><p><strong>Status: " << escaped(phase) << "</strong> · "
                 << issues.size() << " findings · " << counts["assets_finished"] << " / " << providers.size()
                 << " winning assets processed</p>"
                 << "<p>Grouped by the plugin that declares an asset and by the exact source of a mesh or material "
                    "that requests a dependency. A shared problem can appear in more than one group. These are source "
                    "paths, not guessed Nexus mod identities.</p>"
                 << (fingerprintOnly ? "<p>Fingerprint pass only. No assets were natively decoded or validated.</p>" : targeted ? "<p>Selected asset paths only; other files are indexed but not validated. See assets.jsonl for the checks actually performed.</p>" : "<p>NIF/KF and OSG/Collada scenes, images and BGSM/BGEM materials use native loaders. Compressed "
                    "images retain compressed storage; texel decompression is untested. Other formats receive "
                    "byte-read checks only. Dynamic Lua/MWScript paths, GPU rendering and full mod compatibility are "
                    "untested. Only winning VFS copies are decoded; overrides are in <a "
                    "href=\"assets.jsonl\">assets.jsonl</a>.</p>")
                 << "<p>Overridden/deleted plugin declarations and unused NIF blocks may not be used during gameplay. "
                    "Check each requester status before changing a mod. Missing non-NIF image requests may appear in "
                    "model diagnostics without a separate texture edge. The tool never repairs or deletes files.</p>"
                 << "<p><a href=\"report.json\">Full machine-readable report</a> · <a href=\"issues.jsonl\">Issue "
                    "journal</a> · <a href=\"progress.json\">Progress</a></p>"
                 << "<input id=\"filter\" type=\"search\" placeholder=\"Filter by mod, path, record or error\" "
                    "aria-label=\"Filter findings\"><p id=\"filter-results\" role=\"status\" aria-live=\"polite\"></p>";
            if (cancelled || incomplete)
                html << "<p class=\"error\"><strong>This report is incomplete.</strong> Remaining or unsupported "
                        "inputs were not certified as clean.</p>";
            html << "<details><summary>Counts and exact input sources</summary><table>";
            for (const auto& [name, count] : counts)
                html << "<tr><td>" << escaped(name) << "</td><td>" << count << "</td></tr>";
            html << "</table><h3>Configuration chain</h3><ul>";
            for (const auto& c : configPaths)
                html << "<li><code>" << escaped(c) << "</code></li>";
            html << "</ul><h3>Asset sources, lowest to highest precedence</h3><ol>";
            for (const auto& s : sources)
                html << "<li>" << escaped(s.kind) << ": <code>" << escaped(s.path) << "</code></li>";
            html << "</ol></details>";
            for (const auto& [group, findings] : groups)
            {
                html << "<details class=\"group\" data-group-name=\"" << escaped(group) << "\"><summary>"
                     << escaped(group) << " — " << findings.size() << " total requester rows</summary>";
                for (const auto& [number, c] : findings)
                {
                    const auto& i = issues[number];
                    html << "<article class=\"issue\"><strong class=\"" << i.severity << "\">" << escaped(i.severity)
                         << " · " << escaped(i.code) << "</strong><br><code>" << escaped(i.asset) << "</code>"
                         << "<p>" << escaped(c.status) << " · " << escaped(c.record) << " " << escaped(c.id) << " · "
                         << escaped(c.field) << "</p><p class=\"chain\">";
                    for (std::size_t k = 0; k < c.chain.size(); ++k)
                    {
                        if (k)
                            html << " → ";
                        html << escaped(c.chain[k]);
                    }
                    html << "</p>";
                    if (!c.declared.empty())
                        html << "<p><small>Requested: <code>" << escaped(c.declared) << "</code></small></p>";
                    if (!c.source.empty())
                        html << "<p><small>Requesting source: <code>" << escaped(c.source) << "</code></small></p>";
                    for (const auto& node : c.chain)
                        if (providers.count(node))
                            html << "<p><small>Source of <code>" << escaped(node) << "</code>: <code>"
                                 << escaped(physicalSources.at(node).back()) << "</code></small></p>";
                    if (!provider(i.asset).empty())
                        html << "<p><small>Winning asset provider: <code>" << escaped(provider(i.asset))
                             << "</code></small></p>";
                    html << "<pre>" << escaped(i.detail) << "</pre>";
                    if (i.diagnosticBytes > 65536)
                        html << "<p>Diagnostic text truncated at 65,536 bytes; total emitted " << i.diagnosticBytes
                             << " bytes.</p>";
                    html << "</article>";
                }
                html << "</details>";
            }
            if (issues.empty())
                html << "<p>No findings in the completed checks. Coverage limits above still apply.</p>";
            html << R"(<script>
const filter=document.getElementById('filter');
function filterFindings(){
  const query=filter.value.toLowerCase().trim();
  let visible=0;
  document.querySelectorAll('.group').forEach(group=>{
    const groupMatches=group.dataset.groupName.toLowerCase().includes(query);
    let matches=0;
    group.querySelectorAll('.issue').forEach(issue=>{
      issue.hidden=!groupMatches&&!issue.textContent.toLowerCase().includes(query);
      if(!issue.hidden)++matches;
    });
    group.hidden=matches===0;
    if(query&&matches)group.open=true;
    visible+=matches;
  });
  document.getElementById('filter-results').textContent=visible
    ? visible+' requester rows shown'+(query?' for this filter.':'.')
    : query?'No matching findings.':'No requester findings.';
}
filter.addEventListener('input',filterFindings);
filterFindings();
</script></main></html>
)";
            writeFile(output / "report.html", html.str());
            std::cout << "Report: " << utf8(output / "report.html") << '\n';
        }
    };

    bpo::options_description options()
    {
        bpo::options_description result("OpenMW asset audit (read-only; no game launched)");
        auto add = result.add_options();
        add("help,h", "show options");
        add("version", "show version");
        add("data", bpo::value<Files::MaybeQuotedPathContainer>()->default_value({}, "")->multitoken()->composing(),
            "data directories; last wins");
        add("data-local", bpo::value<Files::MaybeQuotedPath>()->default_value({}, ""),
            "local data directory; highest priority");
        add("fallback-archive", bpo::value<Strings>()->default_value({}, "")->multitoken()->composing(),
            "configured BSA/BA2 archives");
        add("content", bpo::value<Strings>()->default_value({}, "")->multitoken()->composing(), "active content files");
        add("groundcover", bpo::value<Strings>()->default_value({}, "")->multitoken()->composing(),
            "active groundcover plugins");
        add("encoding", bpo::value<std::string>()->default_value("win1252"), "game text encoding");
        add("output", bpo::value<Files::MaybeQuotedPath>(), "new empty report directory, outside scanned data");
        add("targets", bpo::value<Files::MaybeQuotedPath>(), "UTF-8 file of VFS paths to check; all other asset payloads are skipped");
        add("check-output", bpo::bool_switch(), "check output safety and exit without writing files");
        add("usage", bpo::bool_switch(), "export native record/reference usage evidence");
        add("fingerprint-only", bpo::bool_switch(), "hash selected inputs without native decoding (not an asset validation)");
        add("save", bpo::value<Files::MaybeQuotedPath>(), "optional read-only, conservative save reference supplement");
        add("max-assets", bpo::value<std::size_t>()->default_value(0),
            "optional bounded diagnostic run; stopping early produces INCOMPLETE");
        Files::ConfigurationManager::addCommonOptions(result);
        return result;
    }
}

int runAssetAudit(int argc, char** argv)
{
    std::signal(SIGINT, cancel);
    std::signal(SIGTERM, cancel);
    Log::sMinDebugLevel = Debug::Warning;
    Log::sWriteLevel = true;
    // Match RenderingManager's update-only mask for hidden NIF nodes. A zero
    // mask prevents loader visitors from finding initially hidden particle
    // emitters and look-at targets, producing diagnostics absent in the game.
    NifOsg::Loader::setHiddenNodeMask(0x1);
    std::unique_ptr<Audit> audit;
    try
    {
        auto description = options();
        bpo::variables_map variables;
        bpo::store(bpo::command_line_parser(argc, argv).options(description).run(), variables);
        bpo::notify(variables);
        if (variables.count("help"))
        {
            std::cout << description << '\n';
            return 0;
        }
        if (variables.count("version"))
        {
            std::cout << Version::getOpenmwVersionDescription() << '\n';
            return 0;
        }
        Files::ConfigurationManager config(true);
        config.processPaths(variables, fs::current_path());
        config.readConfiguration(variables, description, true, false);
        if (config.getActiveConfigPaths().empty())
            throw std::runtime_error(
                "No base openmw.cfg was loaded. Run beside the supplied configuration or from the engine package.");
        Files::PathContainer dataDirs = Files::asPathContainer(variables["data"].as<Files::MaybeQuotedPathContainer>());
        const auto& local = variables["data-local"].as<Files::MaybeQuotedPath>();
        if (!local.empty())
            dataDirs.push_back(local);
        const auto& resources = variables["resources"].as<Files::MaybeQuotedPath>();
        if (!resources.empty())
            dataDirs.insert(dataDirs.begin(), resources / "vfs");
        fs::path output = variables.count("output")
            ? static_cast<fs::path>(variables["output"].as<Files::MaybeQuotedPath>())
            : fs::current_path().parent_path() / "OpenMW-Asset-Audit-Reports" / ("asset-audit-" + timestamp());
        output = fs::absolute(output);
        for (const auto& data : dataDirs)
            if (inside(output, data))
                throw std::runtime_error("Report output must be outside scanned data directories: " + utf8(data));
        for (const auto& path : config.getActiveConfigPaths())
            if (inside(output, path))
                throw std::runtime_error(
                    "Report output must be outside configuration/profile directories: " + utf8(path));
        for (const auto& path : { config.getUserConfigPath(), config.getUserDataPath(), config.getCachePath() })
            if (!path.empty() && inside(output, path))
                throw std::runtime_error(
                    "Report output must be outside game profile, save and cache directories: " + utf8(path));
        if (fs::exists(output) && (!fs::is_directory(output) || !fs::is_empty(output)))
            throw std::runtime_error("Output directory already exists and is not empty; choose a new directory.");
        if (variables["check-output"].as<bool>()) return 0;
        fs::create_directories(output);
        audit = std::make_unique<Audit>(variables["encoding"].as<std::string>());
        audit->output = output;
        audit->limit = variables["max-assets"].as<std::size_t>();
        audit->fingerprintOnly = variables["fingerprint-only"].as<bool>();
        if (variables.count("targets"))
        {
            audit->targeted = true;
            std::ifstream in(variables["targets"].as<Files::MaybeQuotedPath>(), std::ios::binary);
            if (!in) throw std::runtime_error("Cannot read targets file");
            std::string line;
            while (std::getline(in, line))
            {
                if (line.starts_with("\xef\xbb\xbf")) line.erase(0, 3);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (!line.empty()) audit->targets.insert(std::string(Path(line).value()));
            }
            if (in.bad()) throw std::runtime_error("Targets file read failed");
        }
        if (variables["usage"].as<bool>()) audit->usage = std::make_unique<AssetAudit::Usage>(output / "usage.jsonl", audit->encoder);
        audit->inventory.open(output / "assets.jsonl", std::ios::binary);
        audit->inventory.exceptions(std::ios::badbit | std::ios::failbit);
        audit->journal.open(output / "issues.jsonl", std::ios::binary);
        audit->journal.exceptions(std::ios::badbit | std::ios::failbit);
        for (const auto& p : config.getActiveConfigPaths())
        {
            const auto file = p / "openmw.cfg";
            audit->configPaths.push_back(utf8(file));
            try
            {
                audit->hashInput(file);
            }
            catch (const std::exception& e)
            {
                audit->incomplete = true;
                audit->issue("error", "configuration_read_failed", utf8(file), e.what());
            }
        }
        Files::PathContainer existing;
        for (const auto& p : dataDirs)
        {
            if (fs::is_directory(p))
                existing.push_back(p);
            else
            {
                audit->incomplete = true;
                audit->issue("error", "missing_data_directory", utf8(p),
                    "Configured data directory is absent; its assets were not scanned.");
            }
        }
        const Files::Collections collections(existing);
        audit->phase = "indexing archives";
        audit->progress(true);
        for (const auto& name : variables["fallback-archive"].as<Strings>())
        {
            if (cancelled)
                break;
            try
            {
                const auto p = collections.getPath(name);
                audit->indexSource({ "archive", utf8(p) },
                    [&] { return VFS::makeBsaArchive(p, &audit->encoder.getStatelessEncoder()); });
            }
            catch (const std::exception& e)
            {
                audit->incomplete = true;
                audit->issue("error", "archive_load_failed", name, e.what());
            }
            audit->progress();
        }
        std::set<fs::path> seen;
        for (const auto& p : existing)
        {
            if (cancelled)
                break;
            if (!seen.insert(p).second)
                continue;
            try
            {
                audit->indexSource(
                    { "data directory", utf8(p) }, [&] { return std::make_unique<VFS::FileSystemArchive>(p); });
            }
            catch (const std::exception& e)
            {
                audit->incomplete = true;
                audit->issue("error", "data_directory_scan_failed", utf8(p), e.what());
            }
            audit->progress();
        }
        audit->vfs.buildIndex();
        AssetAudit::Sha256 indexHash;
        for (const auto& [path, providers] : audit->providers)
        {
            Json j; j.beginArray().value(path).value(audit->provider(path)).endArray();
            indexHash.update(j.text()); indexHash.update("\n");
            if (audit->targets.count(path)) ++audit->counts["selected_existing_assets"];
        }
        audit->indexSha256 = indexHash.finish();
        for (const auto& target : audit->targets)
            if (!audit->providers.count(target)) ++audit->counts["selected_missing_assets"];
        if (audit->providers.empty())
        {
            audit->incomplete = true;
            audit->issue(
                "error", "empty_asset_inventory", "", "No winning assets were indexed. This is not a clean audit.");
        }
        audit->phase = "plugin resource references";
        audit->progress(true);
        for (const auto& name : variables["content"].as<Strings>())
        {
            if (cancelled)
                break;
            audit->plugin(name, collections);
        }
        for (const auto& name : variables["groundcover"].as<Strings>())
        {
            if (cancelled)
                break;
            audit->plugin(name, collections, true);
        }
        if (variables.count("save")) audit->hashInput(variables["save"].as<Files::MaybeQuotedPath>());
        if (audit->usage)
        {
            if (variables.count("save"))
            {
                const fs::path save = variables["save"].as<Files::MaybeQuotedPath>();
                audit->usage->save(save);
            }
            audit->phase = "script source evidence";
            for (const auto& [path, unused] : audit->providers)
            {
                if (cancelled) break;
                if (Misc::getFileExtension(path) != "lua") continue;
                try
                {
                    auto in = audit->vfs.get(Path(path));
                    const auto source = AssetAudit::Usage::readText(*in);
                    Json j; j.beginObject().pair("event", "lua_source").pair("path", path)
                        .pair("source", audit->provider(path)).pair("text", source).endObject();
                    audit->usage->emit(j);
                }
                catch (const std::exception& e) { audit->usage->gap(path, e.what()); }
                audit->progress();
            }
            audit->usage->finish();
        }
        audit->phase = "asset loading";
        audit->progress(true);
        for (const auto& [asset, providers] : audit->providers)
        {
            if (audit->targeted && !audit->targets.count(asset)) continue;
            if (cancelled)
                break;
            if (audit->limit && audit->counts["assets_finished"] >= audit->limit)
            {
                audit->incomplete = true;
                break;
            }
            audit->scan(asset);
            audit->progress();
        }
        audit->finish();
        if (cancelled)
            return 3;
        if (audit->incomplete)
            return 2;
        return std::any_of(
                   audit->issues.begin(), audit->issues.end(), [](const auto& i) { return i.severity == "error"; })
            ? 1
            : 0;
    }
    catch (const std::exception& e)
    {
        std::cerr << "Asset audit failed: " << e.what() << '\n';
        if (audit)
        {
            try
            {
                audit->incomplete = true;
                audit->issue("error", "audit_aborted", "", e.what());
                audit->finish();
            }
            catch (const std::exception& reportError)
            {
                std::cerr << "Could not finish report: " << reportError.what() << '\n';
            }
        }
        return 2;
    }
}

#ifdef _WIN32
int wmain(int argc, wchar_t** argv)
{
    // Windows CRT narrow argv loses non-ACP characters in profile/mod paths.
    // OpenMW's option/path readers expect UTF-8.
    try
    {
        std::vector<std::string> utf8Arguments;
        utf8Arguments.reserve(argc);
        for (int n = 0; n < argc; ++n)
            utf8Arguments.push_back(Files::pathToUnicodeString(std::filesystem::path(argv[n])));
        std::vector<char*> pointers;
        for (auto& argument : utf8Arguments)
            pointers.push_back(argument.data());
        pointers.push_back(nullptr);
        return runAssetAudit(argc, pointers.data());
    }
    catch (const std::exception& e)
    {
        std::cerr << "Asset audit argument conversion failed: " << e.what() << '\n';
        return 2;
    }
}
#else
int main(int argc, char** argv)
{
    return runAssetAudit(argc, argv);
}
#endif
