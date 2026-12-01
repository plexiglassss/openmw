#include "shadermanager.hpp"

#include <components/vulkan/bindings.hpp>

#include "materialmap.hpp"

#include <algorithm>
#include <cassert>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <regex>
#include <set>
#include <sstream>
#include <system_error>
#include <unordered_map>

#include <osg/AlphaFunc>
#include <osg/Program>
#include <osg/Uniform>
#include <osg/buffered_value>
#include <osgViewer/Viewer>

#include <components/debug/debuglog.hpp>
#include <components/diagnostics/identity.hpp>
#include <components/files/conversion.hpp>
#include <components/misc/hash.hpp>
#include <components/misc/pathhelpers.hpp>
#include <components/misc/strings/algorithm.hpp>
#include <components/misc/strings/conversion.hpp>
#include <components/settings/classic.hpp>
#include <components/settings/settings.hpp>
#include <components/sceneutil/compilepriority.hpp>
#include <components/settings/shading.hpp>
#include <components/settings/values.hpp>
#include <components/settings/weather.hpp>

namespace
{
    /// Linked module k owns #line files from k * 1000.
    constexpr int sModuleFiles = 1000;

    // Moves a module's #line file numbers into its range.
    std::string renumberLines(const std::string& text, int base)
    {
        std::string result;
        result.reserve(text.size());
        std::size_t start = 0;
        while (start < text.size())
        {
            std::size_t end = text.find('\n', start);
            if (end == std::string::npos)
                end = text.size();
            const std::string_view line(text.data() + start, end - start);
            int number = 0;
            int file = 0;
            const char* const last = line.data() + line.size();
            std::from_chars_result parsed{ nullptr, std::errc::invalid_argument };
            if (line.starts_with("#line "))
                parsed = std::from_chars(line.data() + 6, last, number);
            if (parsed.ec == std::errc() && parsed.ptr < last && *parsed.ptr == ' ')
                parsed = std::from_chars(parsed.ptr + 1, last, file);
            else
                parsed.ec = std::errc::invalid_argument;
            if (parsed.ec == std::errc() && parsed.ptr == last)
                result += std::format("#line {} {}", number, base + file);
            else
                result += line;
            if (end < text.size())
                result += '\n';
            start = end + 1;
        }
        return result;
    }

    void appendModule(std::string& source, std::string text, int number)
    {
        if (const std::size_t version = text.find("#version"); version != std::string::npos)
            text.erase(version, text.find('\n', version) - version + 1);
        const int base = number * sModuleFiles;
        source += std::format("\n#line 1 {}\n", base);
        source += renumberLines(text, base);
    }

    osg::Shader::Type getShaderType(const std::string& templateName)
    {
        std::string_view ext = Misc::getFileExtension(templateName);

        if (ext == "vert")
            return osg::Shader::VERTEX;
        if (ext == "frag")
            return osg::Shader::FRAGMENT;
        if (ext == "geom")
            return osg::Shader::GEOMETRY;
        if (ext == "comp")
            return osg::Shader::COMPUTE;
        if (ext == "tese")
            return osg::Shader::TESSEVALUATION;
        if (ext == "tesc")
            return osg::Shader::TESSCONTROL;

        throw std::runtime_error("unrecognized shader template name: " + templateName);
    }

    std::string_view getRootPrefix(std::string_view path)
    {
        if (path.starts_with("lib"))
            return "lib";
        else if (path.starts_with("compatibility"))
            return "compatibility";
        else if (path.starts_with("core"))
            return "core";
        else if (path.starts_with("clockwork"))
            return "clockwork";
        return {};
    }

    int getLineNumber(std::string_view source, std::size_t foundPos, int lineNumber, int offset)
    {
        constexpr std::string_view tag = "#line";
        std::size_t lineDirectivePosition = source.rfind(tag, foundPos);
        if (lineDirectivePosition != std::string_view::npos)
        {
            std::size_t lineNumberStart = lineDirectivePosition + tag.size() + 1;
            std::size_t lineNumberEnd = source.find_first_not_of("0123456789", lineNumberStart);
            std::string_view lineNumberString = source.substr(lineNumberStart, lineNumberEnd - lineNumberStart);
            lineNumber = Misc::StringUtils::toNumeric<int>(lineNumberString, 2) + offset;
        }
        else
        {
            lineDirectivePosition = 0;
        }
        lineNumber
            += static_cast<int>(std::count(source.begin() + lineDirectivePosition, source.begin() + foundPos, '\n'));
        return lineNumber;
    }

    bool addLineDirectivesAfterConditionalBlocks(std::string& source)
    {
        for (size_t position = 0; position < source.length();)
        {
            size_t foundPos = source.find("#endif", position);
            foundPos = std::min(foundPos, source.find("#elif", position));
            foundPos = std::min(foundPos, source.find("#else", position));

            if (foundPos == std::string::npos)
                break;

            foundPos = source.find_first_of("\n\r", foundPos);
            foundPos = source.find_first_not_of("\n\r", foundPos);

            if (foundPos == std::string::npos)
                break;

            int lineNumber = getLineNumber(source, foundPos, 1, -1);

            source.replace(foundPos, 0, std::format("#line {}\n", lineNumber));

            position = foundPos;
        }

        return true;
    }

    // Recursively replaces include statements with the actual source of the included files.
    // Adjusts #line statements accordingly and detects cyclic includes.
    // cycleIncludeChecker is the set of files that include this file directly or indirectly, and is intentionally not a
    // reference to allow automatic cleanup.
    bool parseIncludes(const std::filesystem::path& shaderPath, std::string& source, const std::string& fileName,
        int& fileNumber, std::set<std::filesystem::path> cycleIncludeChecker,
        std::set<std::filesystem::path>& includedFiles)
    {
        includedFiles.insert(shaderPath / fileName);
        // An include is cyclic if it is being included by itself
        if (cycleIncludeChecker.insert(shaderPath / fileName).second == false)
        {
            Log(Debug::Error) << "Shader " << fileName << " error: Detected cyclic #includes";
            return false;
        }

        Misc::StringUtils::replaceAll(source, "\r\n", "\n");

        size_t foundPos = 0;
        while ((foundPos = source.find("#include")) != std::string::npos)
        {
            size_t start = source.find('"', foundPos);
            if (start == std::string::npos || start == source.size() - 1)
            {
                Log(Debug::Error) << "Shader " << fileName << " error: Invalid #include";
                return false;
            }
            size_t end = source.find('"', start + 1);
            if (end == std::string::npos)
            {
                Log(Debug::Error) << "Shader " << fileName << " error: Invalid #include";
                return false;
            }
            std::string includeFilename = source.substr(start + 1, end - (start + 1));

            // Check if this include is a relative path
            // TODO: We shouldn't be relying on soft-coded root prefixes, just check if the path exists and fallback to
            // searching root if it doesn't
            if (getRootPrefix(includeFilename).empty())
                includeFilename
                    = Files::pathToUnicodeString(std::filesystem::path(fileName).parent_path() / includeFilename);

            std::filesystem::path includePath = shaderPath / includeFilename;

            // Determine the line number that will be used for the #line directive following the included source
            int lineNumber = getLineNumber(source, foundPos, 0, -1);

            // Include the file recursively
            std::ifstream includeFstream;
            includeFstream.open(includePath);
            if (includeFstream.fail())
            {
                Log(Debug::Error) << "Shader " << fileName << " error: Failed to open include " << includePath << ": "
                                  << std::generic_category().message(errno);
                return false;
            }
            int includedFileNumber = fileNumber++;

            std::stringstream buffer;
            buffer << includeFstream.rdbuf();
            std::string stringRepresentation = buffer.str();
            if (!addLineDirectivesAfterConditionalBlocks(stringRepresentation)
                || !parseIncludes(
                    shaderPath, stringRepresentation, includeFilename, fileNumber, cycleIncludeChecker, includedFiles))
            {
                Log(Debug::Error) << "In file included from " << fileName << "." << lineNumber;
                return false;
            }

            std::stringstream toInsert;
            toInsert << "#line 0 " << includedFileNumber << "\n"
                     << stringRepresentation << "\n#line " << lineNumber << " 0\n";

            source.replace(foundPos, (end - foundPos + 1), toInsert.str());
        }
        return true;
    }
}

namespace Shader
{
    struct HotReloadManager
    {
        using KeysHolder = std::set<const ShaderManager::MapKey*>;

        std::unordered_map<std::string, KeysHolder> mShaderFiles;
        std::unordered_map<std::string, std::set<std::filesystem::path>> templateIncludedFiles;
        std::filesystem::file_time_type mLastAutoRecompileTime;
        bool mHotReloadEnabled;
        bool mTriggerReload;

        HotReloadManager()
        {
            mTriggerReload = false;
            mHotReloadEnabled = false;
            mLastAutoRecompileTime = std::filesystem::file_time_type::clock::now();
        }

        void addShaderFiles(const ShaderManager::MapKey& key)
        {
            const std::set<std::filesystem::path>& shaderFiles = templateIncludedFiles[key.first];
            for (const std::filesystem::path& file : shaderFiles)
            {
                mShaderFiles[Files::pathToUnicodeString(file)].insert(&key);
            }
        }

        void update(ShaderManager& manager, osgViewer::Viewer& viewer, const std::function<void()>& beforeReload)
        {
            auto timeSinceLastCheckMillis = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::filesystem::file_time_type::clock::now() - mLastAutoRecompileTime);
            if ((mHotReloadEnabled && timeSinceLastCheckMillis.count() > 200) || mTriggerReload == true)
            {
                reloadTouchedShaders(manager, viewer, beforeReload);
            }
            mTriggerReload = false;
        }

        void reloadTouchedShaders(
            ShaderManager& manager, osgViewer::Viewer& viewer, const std::function<void()>& beforeReload)
        {
            // The record thread adds files under the same lock.
            std::vector<KeysHolder> touched;
            {
                const std::lock_guard<std::mutex> lock(manager.mMutex);
                for (const auto& [pathShaderToTest, shaderKeys] : mShaderFiles)
                {
                    const std::filesystem::file_time_type writeTime
                        = std::filesystem::last_write_time(pathShaderToTest);
                    if (writeTime.time_since_epoch() > mLastAutoRecompileTime.time_since_epoch())
                        touched.push_back(shaderKeys);
                }
            }
            if (!touched.empty() && beforeReload)
                beforeReload();
            const bool threadsRunningToStop = !touched.empty() && viewer.areThreadsRunning();
            if (threadsRunningToStop)
                viewer.stopThreading();
            {
#ifdef OPENMW_USE_VULKAN
                const std::unique_lock<std::mutex> spirvLock = manager.lockIdleTwins();
                bool reloaded = false;
#endif
                const std::lock_guard<std::mutex> lock(manager.mMutex);
                for (const KeysHolder& shaderKeys : touched)
                {
                    for (const ShaderManager::MapKey* key : shaderKeys)
                    {
                        const auto& [templateName, shaderDefines] = *key;
                        ShaderManager::ShaderMap::iterator shaderIt = manager.mShaders.find(*key);
                        if (shaderIt == manager.mShaders.end())
                        {
                            Log(Debug::Error) << "Failed to find shader " << templateName;
                            continue;
                        }

                        ShaderManager::TemplateMap::iterator templateIt = manager.mShaderTemplates.find(
                            templateName); // Can't be Null, if we're here it means the template was added
                        assert(templateIt != manager.mShaderTemplates.end());
                        std::set<std::filesystem::path> insertedPaths;
                        std::filesystem::path path = (std::filesystem::path(manager.mPath) / templateName);
                        std::ifstream stream;
                        stream.open(path);
                        if (stream.fail())
                        {
                            Log(Debug::Error)
                                << "Failed to open " << path << ": " << std::generic_category().message(errno);
                            continue;
                        }
                        std::stringstream buffer;
                        buffer << stream.rdbuf();

                        // parse includes
                        int fileNumber = 1;
                        std::string source = buffer.str();
                        if (!addLineDirectivesAfterConditionalBlocks(source)
                            || !parseIncludes(std::filesystem::path(manager.mPath), source, templateName, fileNumber,
                                {}, insertedPaths))
                        {
                            break;
                        }
                        std::string shaderSource = source;

                        std::vector<std::string> linkedShaderNames;
                        if (!manager.createSourceFromTemplate(
                                shaderSource, linkedShaderNames, templateName, shaderDefines))
                        {
                            break;
                        }
                        ++manager.mCompileRevision;
#ifdef OPENMW_USE_VULKAN
                        reloaded = reloaded || shaderIt->second->getShaderSource() != shaderSource;
#endif
                        templateIt->second = std::move(source);
#ifdef OPENMW_USE_VULKAN
                        manager.mTemplateReads.erase(templateName);
#endif
                        ++manager.mSourceGeneration;
                        shaderIt->second->setShaderSource(shaderSource);
                    }
                }
#ifdef OPENMW_USE_VULKAN
                if (reloaded)
                {
                    manager.mSpirvPrograms.clear();
                    manager.mSpirvAliases.clear();
                    manager.mAllChangedAt = manager.mDefineGeneration.fetch_add(1, std::memory_order_release) + 1;
                }
#endif
            }
            if (threadsRunningToStop)
                viewer.startThreading();
            mLastAutoRecompileTime = std::filesystem::file_time_type::clock::now();
        }
    };

    ShaderManager::ShaderManager()
    {
        mHotReloadManager = std::make_unique<HotReloadManager>();
    }

    ShaderManager::~ShaderManager() = default;

    void ShaderManager::setShaderPath(const std::filesystem::path& path)
    {
        if (mPath != path)
            ++mCompileRevision;
        mPath = path;
    }

    bool parseForeachDirective(std::string& source, const std::string& templateName, size_t foundPos)
    {
        constexpr std::string_view directiveStart = "$foreach";
        size_t iterNameStart = foundPos + directiveStart.size() + 1;
        size_t iterNameEnd = source.find_first_of(" \n\r()[].;,", iterNameStart);
        if (iterNameEnd == std::string::npos)
        {
            Log(Debug::Error) << "Shader " << templateName << " error: Unexpected EOF";
            return false;
        }
        std::string iteratorName = "$" + source.substr(iterNameStart, iterNameEnd - iterNameStart);

        size_t listStart = iterNameEnd + 1;
        size_t listEnd = source.find_first_of("\n\r", listStart);
        if (listEnd == std::string::npos)
        {
            Log(Debug::Error) << "Shader " << templateName << " error: Unexpected EOF";
            return false;
        }
        std::string_view list = std::string_view(source).substr(listStart, listEnd - listStart);
        std::vector<std::string> listElements;
        if (!list.empty())
            Misc::StringUtils::split(list, listElements, ",");

        size_t contentStart = source.find_first_not_of("\n\r", listEnd);
        constexpr std::string_view directiveEnd = "$endforeach";
        size_t contentEnd = source.find(directiveEnd, contentStart);
        if (contentEnd == std::string::npos)
        {
            Log(Debug::Error) << "Shader " << templateName << " error: Unexpected EOF";
            return false;
        }
        std::string_view content = std::string_view(source).substr(contentStart, contentEnd - contentStart);

        size_t overallEnd = contentEnd + directiveEnd.size();

        int lineNumber = getLineNumber(source, overallEnd, 2, 0);

        std::string replacement;
        for (const std::string& element : listElements)
        {
            std::string contentInstance(content);
            size_t foundIterator;
            while ((foundIterator = contentInstance.find(iteratorName)) != std::string::npos)
                contentInstance.replace(foundIterator, iteratorName.length(), element);
            replacement += contentInstance;
        }
        replacement += "\n#line " + std::to_string(lineNumber);
        source.replace(foundPos, overallEnd - foundPos, replacement);
        return true;
    }

    bool parseLinkDirective(
        std::string& source, std::string& linkTarget, const std::string& templateName, size_t foundPos)
    {
        size_t endPos = foundPos + 5;
        size_t lineEnd = source.find_first_of('\n', endPos);
        // If lineEnd = npos, this is the last line, so no need to check
        std::string linkStatement = source.substr(endPos, lineEnd - endPos);
        std::regex linkRegex(R"r(\s*"([^"]+)"\s*)r" // Find any quoted string as the link name -> match[1]
                             R"r((if\s+)r" // Begin optional condition -> match[2]
                             R"r((!)?\s*)r" // Optional ! -> match[3]
                             R"r(([_a-zA-Z0-9]+)?)r" // The condition -> match[4]
                             R"r()?\s*)r" // End optional condition -> match[2]
        );
        std::smatch linkMatch;
        bool hasCondition = false;
        std::string linkConditionExpression;
        if (std::regex_match(linkStatement, linkMatch, linkRegex))
        {
            linkTarget = linkMatch[1].str();
            hasCondition = !linkMatch[2].str().empty();
            linkConditionExpression = linkMatch[4].str();
        }
        else
        {
            Log(Debug::Error) << "Shader " << templateName << " error: Expected a shader filename to link";
            return false;
        }
        if (linkTarget.empty())
        {
            Log(Debug::Error) << "Shader " << templateName << " error: Empty link name";
            return false;
        }

        if (hasCondition)
        {
            bool condition = !(linkConditionExpression.empty() || linkConditionExpression == "0");
            if (linkMatch[3].str() == "!")
                condition = !condition;

            if (!condition)
                linkTarget.clear();
        }

        source.replace(foundPos, lineEnd - foundPos, "");
        return true;
    }

    bool parseDirectives(std::string& source, std::vector<std::string>& linkedShaderTemplateNames,
        const ShaderManager::DefineMap& defines, const ShaderManager::DefineMap& globalDefines,
        const std::string& templateName)
    {
        const char escapeCharacter = '$';
        size_t foundPos = 0;

        while ((foundPos = source.find(escapeCharacter, foundPos)) != std::string::npos)
        {
            size_t endPos = source.find_first_of(" \n\r()[].;,", foundPos);
            if (endPos == std::string::npos)
            {
                Log(Debug::Error) << "Shader " << templateName << " error: Unexpected EOF";
                return false;
            }
            std::string_view directive = std::string_view(source).substr(foundPos + 1, endPos - (foundPos + 1));
            if (directive == "foreach")
            {
                if (!parseForeachDirective(source, templateName, foundPos))
                    return false;
            }
            else if (directive == "link")
            {
                std::string linkTarget;
                if (!parseLinkDirective(source, linkTarget, templateName, foundPos))
                    return false;
                if (!linkTarget.empty() && linkTarget != templateName)
                    linkedShaderTemplateNames.push_back(std::move(linkTarget));
            }
            else
            {
                Log(Debug::Error) << "Shader " << templateName << " error: Unknown shader directive: $" << directive;
                return false;
            }
        }

        return true;
    }

    bool parseDefines(std::string& source, const ShaderManager::DefineMap& defines,
        const ShaderManager::DefineMap& globalDefines, const std::string& templateName)
    {
        const char escapeCharacter = '@';
        size_t foundPos = 0;
        std::vector<std::string> forIterators;
        while ((foundPos = source.find(escapeCharacter)) != std::string::npos)
        {
            size_t endPos = source.find_first_of(" \n\r()[].;,", foundPos);
            if (endPos == std::string::npos)
            {
                Log(Debug::Error) << "Shader " << templateName << " error: Unexpected EOF";
                return false;
            }
            std::string define = source.substr(foundPos + 1, endPos - (foundPos + 1));
            ShaderManager::DefineMap::const_iterator defineFound = defines.find(define);
            ShaderManager::DefineMap::const_iterator globalDefineFound = globalDefines.find(define);
            if (define == "foreach")
            {
                source.replace(foundPos, 1, "$");
                size_t iterNameStart = endPos + 1;
                size_t iterNameEnd = source.find_first_of(" \n\r()[].;,", iterNameStart);
                if (iterNameEnd == std::string::npos)
                {
                    Log(Debug::Error) << "Shader " << templateName << " error: Unexpected EOF";
                    return false;
                }
                forIterators.push_back(source.substr(iterNameStart, iterNameEnd - iterNameStart));
            }
            else if (define == "endforeach")
            {
                source.replace(foundPos, 1, "$");
                if (forIterators.empty())
                {
                    Log(Debug::Error) << "Shader " << templateName << " error: endforeach without foreach";
                    return false;
                }
                else
                    forIterators.pop_back();
            }
            else if (define == "link")
            {
                source.replace(foundPos, 1, "$");
            }
            else if (std::find(forIterators.begin(), forIterators.end(), define) != forIterators.end())
            {
                source.replace(foundPos, 1, "$");
            }
            else if (defineFound != defines.end())
            {
                source.replace(foundPos, endPos - foundPos, defineFound->second);
            }
            else if (globalDefineFound != globalDefines.end())
            {
                source.replace(foundPos, endPos - foundPos, globalDefineFound->second);
            }
            else
            {
                Log(Debug::Error) << "Shader " << templateName << " error: Undefined " << define;
                return false;
            }
        }
        return true;
    }

    /// Sources of one define map, by template name.
    struct ShaderManager::BuiltSources
    {
        using Source = std::pair<std::string, std::vector<std::string>>;
        std::uint64_t mGeneration = 0;
        /// Empty entries failed and logged already.
        std::map<std::string, std::optional<Source>> mSources;

        /// Whether the built source is valid; nullopt when absent.
        std::optional<bool> take(const std::string& name, std::string& source, std::vector<std::string>& links)
        {
            const auto found = mSources.find(name);
            if (found == mSources.end())
                return std::nullopt;
            const bool valid = found->second.has_value();
            if (valid)
            {
                source = std::move(found->second->first);
                links = std::move(found->second->second);
            }
            mSources.erase(found);
            return valid;
        }
    };

    std::size_t ShaderManager::hashShaderKey(std::string_view templateName, const DefineMap& defines)
    {
        std::size_t result = std::hash<std::string_view>{}(templateName);
        for (const auto& [name, value] : defines)
        {
            Misc::hashCombine(result, name);
            Misc::hashCombine(result, value);
        }
        return result;
    }

    bool ShaderManager::isCurrent(const std::string& name, const DefineMap& defines) const
    {
        const auto found = mShaders.find(std::pair<const std::string&, const DefineMap&>(name, defines));
        if (found == mShaders.end())
            return false;
#ifdef OPENMW_USE_VULKAN
        // Stale sources rebuild outside the lock too.
        return found->second == nullptr || !mStaleShaders.contains(found->second.get());
#else
        return true;
#endif
    }

    namespace
    {
        bool expandTemplate(std::string& source, std::vector<std::string>& links, const std::string& templateName,
            const ShaderManager::DefineMap& defines, const ShaderManager::DefineMap& globals)
        {
            return parseDefines(source, defines, globals, templateName)
                && parseDirectives(source, links, defines, globals, templateName);
        }
    }

    ShaderManager::BuiltSources ShaderManager::buildSources(
        std::unique_lock<std::mutex>& lock, const std::string& templateName, const DefineMap& defines)
    {
        BuiltSources built{ mSourceGeneration, {} };
        DefineMap globals;
        std::vector<std::string> pending{ templateName };
        while (!pending.empty())
        {
            std::vector<std::pair<std::string, std::string>> work;
            for (std::string& name : pending)
            {
                if (getRootPrefix(name).empty())
                    name.insert(0, "compatibility/");
                if (built.mSources.contains(name) || isCurrent(name, defines))
                    continue;
                // First reads of a template stay under the lock.
                const auto templateIt = mShaderTemplates.find(name);
                if (templateIt == mShaderTemplates.end())
                    continue;
                built.mSources.emplace(name, std::nullopt);
                work.emplace_back(name, templateIt->second);
            }
            pending.clear();
            if (work.empty())
                break;
            if (globals.empty())
                globals = mGlobalDefines;
            lock.unlock();
            for (auto& [name, source] : work)
            {
                std::vector<std::string> links;
                if (!expandTemplate(source, links, name, defines, globals))
                    continue;
                pending.insert(pending.end(), links.begin(), links.end());
                built.mSources[name] = BuiltSources::Source(std::move(source), std::move(links));
            }
            lock.lock();
            if (mSourceGeneration != built.mGeneration)
                return BuiltSources{ mSourceGeneration, {} };
        }
        return built;
    }

    osg::ref_ptr<osg::Shader> ShaderManager::getShader(
        std::string templateName, const ShaderManager::DefineMap& defines, std::optional<osg::Shader::Type> type)
    {
        if (getRootPrefix(templateName).empty())
            templateName.insert(0, "compatibility/");
        // Hashing outside the lock keeps lookups short.
        const std::size_t hash = hashShaderKey(templateName, defines);
        std::unique_lock<std::mutex> lock(mMutex);
        for (auto [entry, end] = mShaderHashes.equal_range(hash); entry != end; ++entry)
        {
            const auto& [key, shader] = *entry->second;
            if (key.first != templateName || key.second != defines)
                continue;
#ifdef OPENMW_USE_VULKAN
            if (mStaleShaders.contains(shader.get()))
                break;
#endif
            return shader;
        }
        BuiltSources built = buildSources(lock, templateName, defines);
        return getShaderInternal(std::move(templateName), defines, type, &built);
    }

    osg::ref_ptr<osg::Shader> ShaderManager::getShaderInternal(std::string templateName,
        const ShaderManager::DefineMap& defines, std::optional<osg::Shader::Type> type, BuiltSources* built)
    {
        // TODO: Implement mechanism to switch to core or compatibility profile shaders.
        // This logic is temporary until core support is supported.
        if (getRootPrefix(templateName).empty())
            templateName = "compatibility/" + templateName;
        if (built != nullptr && built->mGeneration != mSourceGeneration)
            built = nullptr;

        // read the template if we haven't already
        TemplateMap::iterator templateIt = mShaderTemplates.find(templateName);
        std::set<std::filesystem::path> insertedPaths;

        if (templateIt == mShaderTemplates.end())
        {
            std::filesystem::path path = mPath / templateName;
            std::ifstream stream;
            stream.open(path);
            if (stream.fail())
            {
                Log(Debug::Error) << "Failed to open shader " << path << ": " << std::generic_category().message(errno);
                return nullptr;
            }
            std::stringstream buffer;
            buffer << stream.rdbuf();

            // parse includes
            int fileNumber = 1;
            std::string source = buffer.str();
            if (!addLineDirectivesAfterConditionalBlocks(source)
                || !parseIncludes(mPath, source, templateName, fileNumber, {}, insertedPaths))
                return nullptr;
            mHotReloadManager->templateIncludedFiles[templateName] = std::move(insertedPaths);
            templateIt = mShaderTemplates.insert(std::make_pair(templateName, source)).first;
        }

        ShaderMap::iterator shaderIt
            = mShaders.find(std::pair<const std::string&, const DefineMap&>(templateName, defines));
        if (shaderIt == mShaders.end())
        {
            std::string shaderSource;
            std::vector<std::string> linkedShaderNames;
            std::optional<bool> valid;
            if (built != nullptr)
                valid = built->take(templateName, shaderSource, linkedShaderNames);
            if (!valid.has_value())
            {
                shaderSource = templateIt->second;
                valid = createSourceFromTemplate(shaderSource, linkedShaderNames, templateName, defines);
            }
            if (!*valid)
            {
                // Add to the cache anyway to avoid logging the same error over and over.
                const auto failed = mShaders.insert(std::make_pair(std::make_pair(templateName, defines), nullptr));
                if (failed.second)
                    mShaderHashes.emplace(hashShaderKey(templateName, defines), failed.first);
                return nullptr;
            }

            osg::ref_ptr<osg::Shader> shader(new osg::Shader(type ? *type : getShaderType(templateName)));
            shader->setShaderSource(shaderSource);
            // Assign a unique prefix to allow the SharedStateManager to compare shaders efficiently.
            // Append shader source filename for debugging.
            static unsigned int counter = 0;
            shader->setName(std::format("{} {}", counter++, templateName));

            getLinkedShaders(shader, linkedShaderNames, defines, built);

            const auto inserted = mShaders.insert(std::make_pair(std::make_pair(templateName, defines), shader));
            shaderIt = inserted.first;
            mShaderKeys.emplace(shader.get(), &shaderIt->first);
            mHotReloadManager->addShaderFiles(shaderIt->first);
            if (inserted.second)
                mShaderHashes.emplace(hashShaderKey(templateName, defines), shaderIt);
        }
#ifdef OPENMW_USE_VULKAN
        else if (shaderIt->second != nullptr && mStaleShaders.erase(shaderIt->second.get()) != 0)
        {
            std::string shaderSource;
            std::vector<std::string> linkedShaderNames;
            std::optional<bool> valid;
            if (built != nullptr)
                valid = built->take(templateName, shaderSource, linkedShaderNames);
            if (!valid.has_value())
            {
                shaderSource = templateIt->second;
                valid = createSourceFromTemplate(shaderSource, linkedShaderNames, templateName, defines);
            }
            if (*valid)
            {
                shaderIt->second->setShaderSource(shaderSource);
                getLinkedShaders(shaderIt->second, linkedShaderNames, defines, built);
            }
        }
#endif
        return shaderIt->second;
    }

    std::optional<std::string> ShaderManager::getUnifiedSource(
        const std::string& templateName, const ShaderManager::DefineMap& defines, osg::Shader::Type stage)
    {
        std::string source;
        std::vector<std::string> modules;
        {
            std::unique_lock<std::mutex> lock(mMutex);
            BuiltSources built = buildSources(lock, templateName, defines);
            const osg::ref_ptr<osg::Shader> shader = getShaderInternal(templateName, defines, stage, &built);
            if (shader == nullptr)
                return std::nullopt;

            source = shader->getShaderSource();
            const auto linkedIt = mLinkedShaders.find(shader);
            if (linkedIt != mLinkedShaders.end())
            {
                std::set<const osg::Shader*> appended;
                for (const osg::ref_ptr<osg::Shader>& module : linkedIt->second)
                {
                    // Two include paths link the same module.
                    if (appended.insert(module.get()).second)
                        modules.push_back(module->getShaderSource());
                }
            }
        }
        int moduleNumber = 0;
        for (std::string& module : modules)
            appendModule(source, std::move(module), ++moduleNumber);
        return source;
    }

    class SamplerProgram : public osg::Program, public SceneUtil::SplitShaderCompilation
    {
    public:
        SamplerProgram() = default;
        SamplerProgram(const ShaderManager::SamplerBindingMap& samplers, ProgramCapability capabilities);
        SamplerProgram(const ShaderManager::SamplerBindingMap& samplers, ProgramCapability capabilities,
            const osg::Program& other, const osg::CopyOp& copyop);
        SamplerProgram(const SamplerProgram& other, const osg::CopyOp& copyop = osg::CopyOp::SHALLOW_COPY);

        META_Object(Shader, SamplerProgram)

        int compare(const osg::StateAttribute& other) const override;
        bool hasSamplers(const ShaderManager::SamplerBindingMap& samplers) const;
        ShaderManager::SamplerBindingMap getSamplers() const;
        std::optional<int> getSamplerUnit(std::string_view name) const;
        ProgramCapability getCapabilities() const { return mCapabilities; }

        void apply(osg::State& state) const override;

        void resizeGLObjectBuffers(unsigned int maxSize) override;

    private:
        std::vector<osg::ref_ptr<osg::Uniform>> mSamplers;
        mutable osg::buffered_value<const PerContextProgram*> mApplied;
        ProgramCapability mCapabilities = ProgramCapability::None;
    };

    SamplerProgram::SamplerProgram(const ShaderManager::SamplerBindingMap& samplers, ProgramCapability capabilities)
        : mCapabilities(capabilities)
    {
        for (const auto& [name, unit] : samplers)
            mSamplers.emplace_back(new osg::Uniform(name.c_str(), unit));
    }

    SamplerProgram::SamplerProgram(const ShaderManager::SamplerBindingMap& samplers, ProgramCapability capabilities,
        const osg::Program& other, const osg::CopyOp& copyop)
        : osg::Program(other, copyop)
        , mCapabilities(capabilities)
    {
        for (const auto& [name, index] : other.getUniformBlockBindingList())
            addBindUniformBlock(name, index);
        for (const auto& [name, unit] : samplers)
            mSamplers.emplace_back(new osg::Uniform(name.c_str(), unit));
    }

    SamplerProgram::SamplerProgram(const SamplerProgram& other, const osg::CopyOp& copyop)
        : SamplerProgram({}, other.mCapabilities, other, copyop)
    {
        mSamplers = other.mSamplers;
    }

    int SamplerProgram::compare(const osg::StateAttribute& other) const
    {
        COMPARE_StateAttribute_Types(SamplerProgram, other);
        const int result = osg::Program::compare(other);
        if (result != 0)
            return result;
        COMPARE_StateAttribute_Parameter(mCapabilities);
        COMPARE_StateAttribute_Parameter(mSamplers.size());
        for (std::size_t i = 0; i < mSamplers.size(); ++i)
        {
            const int sampler = mSamplers[i]->compare(*rhs.mSamplers[i]);
            if (sampler != 0)
                return sampler;
        }
        return 0;
    }

    bool SamplerProgram::hasSamplers(const ShaderManager::SamplerBindingMap& samplers) const
    {
        if (mSamplers.size() != samplers.size())
            return false;
        for (const osg::ref_ptr<osg::Uniform>& sampler : mSamplers)
        {
            int unit = -1;
            sampler->get(unit);
            const auto it = samplers.find(sampler->getName());
            if (it == samplers.end() || it->second != unit)
                return false;
        }
        return true;
    }

    ShaderManager::SamplerBindingMap SamplerProgram::getSamplers() const
    {
        ShaderManager::SamplerBindingMap result;
        for (const osg::ref_ptr<osg::Uniform>& sampler : mSamplers)
        {
            int unit = -1;
            sampler->get(unit);
            result.emplace(sampler->getName(), unit);
        }
        return result;
    }

    std::optional<int> SamplerProgram::getSamplerUnit(std::string_view name) const
    {
        for (const osg::ref_ptr<osg::Uniform>& sampler : mSamplers)
        {
            if (sampler->getName() != name)
                continue;
            int unit = -1;
            sampler->get(unit);
            return unit;
        }
        return std::nullopt;
    }

    std::optional<int> ShaderManager::getSamplerUnit(const osg::Program& program, std::string_view name) const
    {
        const auto* samplerProgram = dynamic_cast<const SamplerProgram*>(&program);
        return samplerProgram != nullptr ? samplerProgram->getSamplerUnit(name) : std::nullopt;
    }

    void SamplerProgram::apply(osg::State& state) const
    {
        const PerContextProgram* pcp = getPCP(state);
        const bool relink = pcp->needsLink();

        osg::Program::apply(state);

        if (state.getLastAppliedProgramObject() != pcp)
            return;

        const PerContextProgram*& applied = mApplied[state.getContextID()];
        if (applied == pcp && !relink)
            return;

        for (const osg::ref_ptr<osg::Uniform>& sampler : mSamplers)
            pcp->apply(*sampler);
        applied = pcp;
    }

    void SamplerProgram::resizeGLObjectBuffers(unsigned int maxSize)
    {
        osg::Program::resizeGLObjectBuffers(maxSize);
        mApplied.resize(maxSize);
    }

    osg::ref_ptr<osg::Program> ShaderManager::getProgram(const std::string& templateName, const DefineMap& defines,
        const osg::Program* programTemplate, const SamplerBindingMap& samplers, ProgramCapability capabilities)
    {
        const std::string prefix = getRootPrefix(templateName).empty() ? "compatibility/" + templateName : templateName;
        const std::string vertexName = prefix + ".vert";
        const std::string fragmentName = prefix + ".frag";
        std::unique_lock lock(mMutex);
        const auto current = [&](const std::string& name) {
            const auto found = mShaders.find(std::pair<const std::string&, const DefineMap&>(name, defines));
#ifdef OPENMW_USE_VULKAN
            if (found != mShaders.end() && mStaleShaders.contains(found->second.get()))
                return mShaders.end();
#endif
            return found;
        };
        auto vertex = current(vertexName);
        auto fragment = current(fragmentName);
        std::unique_lock<std::mutex> preparation;
        if (vertex == mShaders.end() || fragment == mShaders.end())
        {
            // Several model workers can need the same cold permutation. Let one
            // expand it while the others wait without holding the cache lock.
            // Bound lock storage; hash collisions only serialize preparation.
            static std::array<std::mutex, 64> preparationMutexes;
            lock.unlock();
            std::size_t hash = hashShaderKey(prefix, defines);
            Misc::hashCombine(hash, this);
            preparation = std::unique_lock(preparationMutexes[hash % preparationMutexes.size()]);
            lock.lock();
            vertex = current(vertexName);
            fragment = current(fragmentName);
        }
        osg::ref_ptr<osg::Shader> vert;
        osg::ref_ptr<osg::Shader> frag;
        if (vertex != mShaders.end() && fragment != mShaders.end())
        {
            // Cache hits need no work-list allocation or source-template lookup.
            vert = vertex->second;
            frag = fragment->second;
        }
        else
        {
            // Model workers request complete programs. Expand their independent
            // permutations outside the shared cache lock, just as getShader does.
            // Publication remains locked; stale expansions are discarded if global
            // defines changed while either stage was being prepared.
            BuiltSources vertexSources = buildSources(lock, vertexName, defines);
            BuiltSources fragmentSources = buildSources(lock, fragmentName, defines);
            vert = getShaderInternal(vertexName, defines, std::nullopt, &vertexSources);
            frag = getShaderInternal(fragmentName, defines, std::nullopt, &fragmentSources);
        }
        // Current shaders are published. Program construction needs only the
        // cache lock, not the coordination lock for source preparation.
        if (preparation.owns_lock())
            preparation.unlock();

        if (!vert || !frag)
            throw std::runtime_error("failed initializing shader: " + templateName);

        return getProgramInternal(vert, frag, programTemplate, samplers, capabilities);
    }

    osg::ref_ptr<osg::Program> ShaderManager::getProgram(osg::ref_ptr<osg::Shader> vertexShader,
        osg::ref_ptr<osg::Shader> fragmentShader, const osg::Program* programTemplate,
        const SamplerBindingMap& samplers, ProgramCapability capabilities)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        return getProgramInternal(vertexShader, fragmentShader, programTemplate, samplers, capabilities);
    }

    osg::ref_ptr<osg::Program> ShaderManager::getProgramInternal(const osg::ref_ptr<osg::Shader>& vertexShader,
        const osg::ref_ptr<osg::Shader>& fragmentShader, const osg::Program* programTemplate,
        const SamplerBindingMap& samplers, ProgramCapability capabilities)
    {
        const auto key = std::make_pair(vertexShader, fragmentShader);
        const auto [begin, end] = mPrograms.equal_range(key);
        for (auto it = begin; it != end; ++it)
        {
            const auto* cached = static_cast<const SamplerProgram*>(it->second.get());
            if (cached->hasSamplers(samplers) && cached->getCapabilities() == capabilities)
                return it->second;
        }
        if (!programTemplate)
            programTemplate = mProgramTemplate;
        osg::ref_ptr<SamplerProgram> program = programTemplate
            ? new SamplerProgram(samplers, capabilities, *programTemplate, osg::CopyOp::SHALLOW_COPY)
            : new SamplerProgram(samplers, capabilities);
        if (vertexShader)
        {
            program->addShader(vertexShader);
            // Custom OpenGL layouts use these attributes only when their helper is present.
            const auto& source = vertexShader->getShaderSource();
            if (source.find("attribute vec4 fallbackTangent;") != std::string::npos)
                program->addBindAttribLocation("fallbackTangent", 6);
            if (source.find("attribute vec4 openmwRigWeights;") != std::string::npos)
            {
                program->addBindAttribLocation("openmwRigWeights", 4);
                program->addBindAttribLocation("openmwRigIndices", 5);
            }
            addLinkedShaders(vertexShader, program);
        }
        if (fragmentShader)
        {
            program->addShader(fragmentShader);
            addLinkedShaders(fragmentShader, program);
        }
        mPrograms.emplace_hint(end, key, program);
        return program;
    }

    namespace
    {
        void applyUberDefines(ShaderManager::DefineMap& defines, bool diffuseOnly)
        {
            for (std::size_t i = 0; i < sObjectMapCount; ++i)
            {
                const MaterialMap map = static_cast<MaterialMap>(i);
                const bool enabled = !diffuseOnly || map == MaterialMap::Diffuse;
                const std::string name(sMaterialMapNames[i]);
                defines[name] = enabled ? "1" : "0";
                defines[name + "UV"] = "0";
            }
            defines["gpuUber"] = "1";
        }

#ifdef OPENMW_USE_VULKAN
        /// A twin whose fragment stage can discard.
        bool discardsAlpha(const ShaderManager::DefineMap& defines)
        {
            const auto found = defines.find("alphaFunc");
            return found != defines.end() && found->second != std::to_string(osg::AlphaFunc::ALWAYS);
        }

        /// OSG's import_defines pragmas: state defines as lines.
        void importStateDefines(std::string& source, const ShaderManager::DefineMap& defines)
        {
            std::string lines;
            for (std::size_t pragma = source.find("import_defines"); pragma != std::string::npos;
                 pragma = source.find("import_defines", pragma + 1))
            {
                const std::size_t open = source.find('(', pragma);
                const std::size_t close = source.find(')', open);
                if (open == std::string::npos || close == std::string::npos)
                    break;
                std::size_t name = open + 1;
                while (name < close)
                {
                    const std::size_t comma = std::min(source.find(',', name), close);
                    const std::size_t first = source.find_first_not_of(" \t", name);
                    const std::size_t last = source.find_last_not_of(" \t", comma - 1);
                    if (first < comma && last >= first)
                        if (const auto found = defines.find(source.substr(first, last - first + 1));
                            found != defines.end())
                            lines += std::format("#define {} {}\n", found->first, found->second);
                    name = comma + 1;
                }
            }
            if (lines.empty())
                return;
            const std::size_t version = source.find('\n', source.find("#version"));
            source.insert(version == std::string::npos ? 0 : version + 1, lines);
        }

        auto environmentKey(const std::string& name, SpirvTarget target, ShaderManager::DefineMap defines)
        {
            defines.erase("envMapUV");
            return std::tuple{ name, target, std::move(defines) };
        }

        std::string describeDefines(const ShaderManager::DefineMap& defines)
        {
            std::string text;
            for (const auto& [name, value] : defines)
            {
                text += ' ';
                text += name;
                text += '=';
                text += value;
            }
            return text;
        }
#endif

        bool uberMapEnabled(const ShaderManager::DefineMap& defines, MaterialMap map)
        {
            const auto found = defines.find(materialMapName(map));
            return found != defines.end() && found->second == "1";
        }

        /// True when every map of the material reads the first UV set.
        bool firstUvOnly(const ShaderManager::DefineMap& defines)
        {
            for (std::size_t i = 0; i < sObjectMapCount; ++i)
            {
                const std::string name(sMaterialMapNames[i]);
                const auto enabled = defines.find(name);
                if (enabled == defines.end() || enabled->second != "1")
                    continue;
                const auto unit = defines.find(name + "UV");
                if (unit != defines.end() && unit->second != "0")
                    return false;
            }
            for (const char* fallback : { "fallbackNormalMap", "fallbackSpecularMap" })
            {
                const auto enabled = defines.find(fallback);
                const auto unit = defines.find(std::string(fallback) + "UV");
                if (enabled != defines.end() && enabled->second == "1"
                    && unit != defines.end() && unit->second != "0")
                    return false;
            }
            return true;
        }

        bool uberBeyondDiffuse(const ShaderManager::DefineMap& defines)
        {
            for (std::size_t i = 0; i < sObjectMapCount; ++i)
            {
                const MaterialMap map = static_cast<MaterialMap>(i);
                if (map != MaterialMap::Diffuse && uberMapEnabled(defines, map))
                    return true;
            }
            return false;
        }
    }

    void ShaderManager::applyInstancedDefines(DefineMap& defines, MaterialMode mode)
    {
        defines["gpuInstanced"] = "1";
        defines["gpuMaterial"] = mode != MaterialMode::Legacy ? "1" : "0";
        defines["gpuMaterialArray"] = "0";
        defines["gpuLegacyBindings"] = mode == MaterialMode::Legacy ? "1" : "0";
        defines["gpuArrayBindings"] = "0";
        defines["gpuBindlessBindings"] = mode == MaterialMode::Bindless ? "1" : "0";
        // An instanced twin lights through clusters.
        defines["lightingMethodClustered"] = "1";
        defines["legacyLightList"] = "0";
    }

    osg::ref_ptr<osg::Program> ShaderManager::getInstancedProgram(
        const osg::Program& program, MaterialMode mode, bool full, bool uberMaterial)
    {
        const auto cacheKey = std::make_tuple(osg::ref_ptr<const osg::Program>(&program), mode, full, uberMaterial);
        const auto* samplerProgram = dynamic_cast<const SamplerProgram*>(&program);
        const ProgramCapability capabilities
            = samplerProgram != nullptr ? samplerProgram->getCapabilities() : ProgramCapability::None;
        // Stored keys never change, so they are read unlocked.
        const MapKey* vertexKey = nullptr;
        const MapKey* fragmentKey = nullptr;
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            const auto cached = mInstancedPrograms.find(cacheKey);
            if (cached != mInstancedPrograms.end())
                return cached->second;
            for (unsigned int i = 0; i < program.getNumShaders(); ++i)
            {
                const osg::Shader* shader = program.getShader(i);
                const auto key = mShaderKeys.find(shader);
                if (key == mShaderKeys.end())
                    continue;
                const std::string_view extension = Misc::getFileExtension(key->second->first);
                if (shader->getType() == osg::Shader::VERTEX && extension == "vert")
                    vertexKey = key->second;
                else if (shader->getType() == osg::Shader::FRAGMENT && extension == "frag")
                    fragmentKey = key->second;
            }
        }

        const bool supported = vertexKey != nullptr && fragmentKey != nullptr
            && hasCapability(capabilities, ProgramCapability::Instanced);
        DefineMap vertexDefines;
        DefineMap fragmentDefines;
        if (supported)
        {
            // Materials that keep to the first UV set still share uber programs.
            const bool uber = hasCapability(capabilities, ProgramCapability::UberMaterial)
                && (uberMaterial || (firstUvOnly(vertexKey->second) && firstUvOnly(fragmentKey->second)));
            // Diffuse-only materials get a cheaper variant.
            const bool diffuseOnly
                = !full && !uberBeyondDiffuse(vertexKey->second) && !uberBeyondDiffuse(fragmentKey->second);
            const auto twinDefines = [&](const MapKey& key) {
                DefineMap defines = key.second;
                defines["gpuUvSets"] = uberMaterial || firstUvOnly(defines) ? "0" : "1";
                defines["gpuUber"] = "0";
                if (uber && mode != MaterialMode::Legacy)
                    applyUberDefines(defines, diffuseOnly);
                applyInstancedDefines(defines, mode);
                return defines;
            };
            vertexDefines = twinDefines(*vertexKey);
            fragmentDefines = twinDefines(*fragmentKey);
        }

        std::unique_lock<std::mutex> lock(mMutex);
        BuiltSources vertexSources;
        BuiltSources fragmentSources;
        if (supported)
        {
            vertexSources = buildSources(lock, vertexKey->first, vertexDefines);
            fragmentSources = buildSources(lock, fragmentKey->first, fragmentDefines);
        }
        // Another thread may have built it meanwhile.
        const auto cached = mInstancedPrograms.find(cacheKey);
        if (cached != mInstancedPrograms.end())
            return cached->second;

        osg::ref_ptr<osg::Program> result;
        if (supported)
        {
            osg::ref_ptr<osg::Shader> vertex
                = getShaderInternal(vertexKey->first, vertexDefines, std::nullopt, &vertexSources);
            osg::ref_ptr<osg::Shader> fragment
                = getShaderInternal(fragmentKey->first, fragmentDefines, std::nullopt, &fragmentSources);
            if (vertex != nullptr && fragment != nullptr)
            {
                osg::ref_ptr<osg::Program> programTemplate = cloneProgram(&program);
                while (programTemplate->getNumShaders() > 0)
                    programTemplate->removeShader(programTemplate->getShader(0));
                SamplerBindingMap samplers;
                if (samplerProgram != nullptr)
                    samplers = samplerProgram->getSamplers();
                if (mode == MaterialMode::Bindless)
                    std::erase_if(samplers, [](const auto& sampler) {
                        return std::find(sMaterialMapNames.begin(), sMaterialMapNames.end(), sampler.first)
                            != sMaterialMapNames.end() || sampler.first == "fallbackNormalMap"
                            || sampler.first == "fallbackSpecularMap";
                    });
                result = getProgramInternal(vertex, fragment, programTemplate, samplers, capabilities);
                if (!result->getAttribBindingList().contains("instanceSlot"))
                    result->addBindAttribLocation("instanceSlot", sInstanceSlotAttribute);
            }
        }
        mInstancedPrograms.emplace(cacheKey, result);
        return result;
    }

#ifdef OPENMW_USE_VULKAN
    void ShaderManager::applyDepthDefines(DefineMap& defines)
    {
        defines["depthOnly"] = "1";
        if (discardsAlpha(defines))
            defines["depthAlpha"] = "1";
    }

    std::optional<std::uint32_t> ShaderManager::objectUvMask(std::string_view name, const DefineMap& defines)
    {
        if (name != "objects" && name != "compatibility/objects")
            return std::nullopt;
        // Bit zero holds foliage; bit 31 enables UV selection.
        std::uint32_t mask = 0;
        for (std::size_t i = 0; i < sObjectMapCount; ++i)
        {
            const MaterialMap map = static_cast<MaterialMap>(i);
            if (map == MaterialMap::Env || !uberMapEnabled(defines, map))
                continue;
            const auto found = defines.find(std::string(materialMapName(map)) + "UV");
            if (found == defines.end())
                continue;
            const std::string& unit = found->second;
            if (unit.size() != 1 || unit[0] < '0' || unit[0] > '6')
                return std::nullopt;
            mask |= static_cast<std::uint32_t>(unit[0] - '0') << (i * 3 + 1);
        }
        return mask != 0 ? mask | 0x80000000u : 0;
    }

    bool ShaderManager::readsUvSets(const DefineMap& defines)
    {
        const auto sets = defines.find("gpuUvSets");
        return !firstUvOnly(defines) || (sets != defines.end() && sets->second == "1");
    }

    ShaderManager::DefineMap ShaderManager::spirvTwinDefines(
        DefineMap defines, ProgramCapability capabilities, MaterialMode mode, bool full, bool uberMaterial)
    {
        // Supported materials share one uber twin.
        const bool uber
            = hasCapability(capabilities, ProgramCapability::UberMaterial) && (uberMaterial || firstUvOnly(defines));
        const bool diffuseOnly = !full && !uberBeyondDiffuse(defines);
        defines.try_emplace("gpuUvSets", firstUvOnly(defines) ? "0" : "1");
        defines["reverseZ"] = "1";
        defines["gpuUber"] = "0";
        if (uber && mode != MaterialMode::Legacy)
            applyUberDefines(defines, diffuseOnly);
        applyInstancedDefines(defines, mode);
        // Version 450 has no GL_EXT_gpu_shader4.
        defines["useGPUShader4"] = "0";
        return defines;
    }

    struct ShaderManager::StageRelease
    {
        ShaderManager& mManager;
        std::uint64_t mHash;
        ~StageRelease()
        {
            const std::lock_guard<std::mutex> lock(mManager.mSpirvMutex);
            mManager.mSpirvStages.erase(mHash);
            mManager.mSpirvBuilt.notify_all();
        }
    };

    std::unique_lock<std::mutex> ShaderManager::lockIdleTwins()
    {
        std::unique_lock<std::mutex> lock(mSpirvMutex);
        mSpirvBuilt.wait(lock, [this] { return mSpirvBuilding.empty(); });
        return lock;
    }

    void ShaderManager::setSpirvCache(const std::filesystem::path& cachePath)
    {
        std::unique_lock<std::mutex> lock(mSpirvMutex);
        // Stage compiles use the compiler and cache unlocked.
        mSpirvBuilt.wait(lock, [this] { return mSpirvBuilding.empty() && mSpirvStages.empty(); });
        const std::lock_guard<std::mutex> shaderLock(mMutex);
        mSpirvPrograms.clear();
        mSpirvAliases.clear();
        // Sources from older global defines stay stale across entries.
        if (cachePath.empty())
        {
            mSpirvCompiler.reset();
            mSpirvCache.reset();
            return;
        }
        mSpirvCompiler = std::make_unique<SpirvCompiler>();
        mSpirvCache = std::make_unique<SpirvCache>(cachePath);
        mSpirvCache->trimInBackground();
    }

    std::optional<std::vector<std::uint32_t>> ShaderManager::compileSpirv(
        SpirvStage stage, SpirvTarget target, std::string_view source, std::string_view name)
    {
        std::unique_lock<std::mutex> lock(mSpirvMutex);
        if (mSpirvCache == nullptr)
        {
            Log(Debug::Error) << "No SPIR-V cache for " << name;
            return std::nullopt;
        }
        const SpirvKey key = makeSpirvKey(stage, target, source, getSpirvCompilerVersion());
        mSpirvBuilt.wait(lock, [&] { return !mSpirvStages.contains(key.mHash); });
        if (std::optional<std::vector<std::uint32_t>> stored = mSpirvCache->get(key))
            return stored;
        // Other stages and twins compile meanwhile.
        mSpirvStages.insert(key.mHash);
        const StageRelease release{ *this, key.mHash };
        lock.unlock();
        std::optional<SpirvResult> compiled = mSpirvCompiler->compile(stage, target, source, name);
        if (!compiled.has_value())
            return std::nullopt;
        mSpirvCache->put(key, compiled->mCode);
        return std::move(compiled->mCode);
    }

    SpirvLinked ShaderManager::compileLinkedSpirv(
        SpirvTarget target, std::string_view vertex, std::string_view fragment, std::string_view name)
    {
        const SpirvCompiler* compiler = nullptr;
        SpirvCache* cache = nullptr;
        {
            const std::lock_guard<std::mutex> lock(mSpirvMutex);
            compiler = mSpirvCompiler.get();
            cache = mSpirvCache.get();
        }
        if (cache == nullptr)
            return SpirvLinked{ {}, {}, "No SPIR-V cache" };

        std::string pair(vertex);
        pair += '\0';
        pair += fragment;
        const std::string version = getSpirvCompilerVersion() + " linked";
        const SpirvKey vertexKey = makeSpirvKey(SpirvStage::Vertex, target, pair, version);
        const SpirvKey fragmentKey = makeSpirvKey(SpirvStage::Fragment, target, pair, version);
        std::optional<std::vector<std::uint32_t>> cachedVertex = cache->get(vertexKey);
        std::optional<std::vector<std::uint32_t>> cachedFragment = cache->get(fragmentKey);
        if (cachedVertex.has_value() && cachedFragment.has_value())
            return SpirvLinked{ std::move(*cachedVertex), std::move(*cachedFragment), {} };

        SpirvLinked result = compiler->compileLinked(target, vertex, fragment, name);
        if (result.mError.empty())
        {
            cache->put(vertexKey, result.mVertex);
            cache->put(fragmentKey, result.mFragment);
        }
        return result;
    }

    std::optional<std::vector<std::uint32_t>> ShaderManager::compileTemplate(
        const std::string& templateName, const DefineMap& defines, SpirvStage stage, SpirvTarget target)
    {
        const osg::Shader::Type type = stage == SpirvStage::Vertex ? osg::Shader::VERTEX
            : stage == SpirvStage::Fragment                        ? osg::Shader::FRAGMENT
                                                                   : osg::Shader::COMPUTE;
        const std::optional<std::string> source = getUnifiedSource(templateName, defines, type);
        if (!source.has_value())
            return std::nullopt;
        return compileSpirv(stage, target, *source, templateName);
    }

    std::unique_ptr<SpirvProgram> ShaderManager::compileFixedProgram(
        const std::string& vertex, const std::string& fragment, SpirvTarget target, const DefineMap& defines)
    {
        std::optional<std::vector<std::uint32_t>> vertexCode
            = compileTemplate(vertex, defines, SpirvStage::Vertex, target);
        if (!vertexCode.has_value())
            return nullptr;
        std::optional<std::vector<std::uint32_t>> fragmentCode
            = compileTemplate(fragment, defines, SpirvStage::Fragment, target);
        if (!fragmentCode.has_value())
            return nullptr;
        auto program = std::make_unique<SpirvProgram>();
        program->mVertex = std::move(*vertexCode);
        program->mFragment = std::move(*fragmentCode);
        return program;
    }

    ShaderManager::SpirvPrograms ShaderManager::spirvPrograms()
    {
        const std::unique_lock<std::mutex> lock = lockIdleTwins();
        SpirvPrograms programs;
        for (const auto& [request, program] : mSpirvPrograms)
            if (program != nullptr)
                programs.emplace(request, program);
        return programs;
    }

    std::shared_ptr<const SpirvProgram> ShaderManager::findSpirvProgram(const SpirvRequest& request)
    {
        const std::lock_guard<std::mutex> lock(mSpirvMutex);
        const auto found = mSpirvPrograms.find(request);
        if (found != mSpirvPrograms.end())
            return found->second;
        if (mSpirvBuilding.contains(request))
            return nullptr;
        const auto& [name, defines, capabilities, mode, target, full, uber] = request;
        if (!hasCapability(capabilities, ProgramCapability::Instanced))
            return nullptr;
        const DefineMap effective
            = spirvTwinDefines(defines, capabilities, mode, full, uber || objectUvMask(name, defines).has_value());
        if (!effective.contains("envMapUV"))
            return nullptr;
        const auto alias = mSpirvAliases.find(environmentKey(name, target, effective));
        if (alias == mSpirvAliases.end())
            return nullptr;
        const std::lock_guard<std::mutex> sources(mMutex);
        const auto matches = [&](const char* extension, SpirvStage stage, std::uint64_t hash) {
            auto source = residentSource(name + extension, effective);
            if (!source)
                return false;
            importStateDefines(*source, effective);
            return makeSpirvKey(stage, target, *source, getSpirvCompilerVersion()).mHash == hash;
        };
        const auto& program = alias->second;
        return matches(".vert", SpirvStage::Vertex, program->mVertexHash)
                && matches(".frag", SpirvStage::Fragment, program->mFragmentHash)
            ? program
            : nullptr;
    }

    std::optional<std::string> ShaderManager::residentSource(const std::string& name, const DefineMap& defines)
    {
        const auto expand = [&](std::string path, std::vector<std::string>& links) -> std::optional<std::string> {
            if (getRootPrefix(path).empty())
                path.insert(0, "compatibility/");
            const auto found = mShaderTemplates.find(path);
            if (found == mShaderTemplates.end())
                return std::nullopt;
            std::string source = found->second;
            if (!createSourceFromTemplate(source, links, path, defines))
                return std::nullopt;
            return source;
        };
        std::vector<std::string> links;
        auto source = expand(name, links);
        if (!source)
            return std::nullopt;
        int number = 0;
        std::set<std::string> appended;
        for (std::string path : links)
        {
            if (getRootPrefix(path).empty())
                path.insert(0, "compatibility/");
            if (!appended.insert(path).second)
                continue;
            std::vector<std::string> nested;
            auto module = expand(path, nested);
            if (!module)
                return std::nullopt;
            appendModule(*source, std::move(*module), ++number);
        }
        return source;
    }

    std::shared_ptr<const SpirvProgram> ShaderManager::getSpirvProgram(const SpirvRequest& cacheKey)
    {
        const auto& [templateName, defines, capabilities, mode, target, full, uberMaterial] = cacheKey;
        std::unique_lock<std::mutex> lock(mSpirvMutex);
        mSpirvBuilt.wait(lock, [&] { return !mSpirvBuilding.contains(cacheKey); });
        const auto cached = mSpirvPrograms.find(cacheKey);
        if (cached != mSpirvPrograms.end())
            return cached->second;

        std::shared_ptr<const SpirvProgram> result;
        if (mSpirvCache == nullptr || !hasCapability(capabilities, ProgramCapability::Instanced))
        {
            mSpirvPrograms.emplace(cacheKey, result);
            return result;
        }
        // Other twins compile meanwhile on other threads.
        mSpirvBuilding.insert(cacheKey);
        lock.unlock();
        try
        {
            result = compileTwin(templateName, defines, capabilities, mode, target, full, uberMaterial);
        }
        catch (...)
        {
            lock.lock();
            mSpirvBuilding.erase(cacheKey);
            mSpirvBuilt.notify_all();
            throw;
        }
        lock.lock();
        mSpirvBuilding.erase(cacheKey);
        mSpirvBuilt.notify_all();
        mSpirvPrograms.emplace(cacheKey, result);
        if (result != nullptr && result->mDefines.contains("envMapUV"))
            mSpirvAliases.try_emplace(environmentKey(templateName, target, result->mDefines), result);
        return result;
    }

    std::shared_ptr<const SpirvProgram> ShaderManager::compileTwin(const std::string& templateName,
        const DefineMap& defines, ProgramCapability capabilities, MaterialMode mode, SpirvTarget target, bool full,
        bool uberMaterial)
    {
        auto program = std::make_shared<SpirvProgram>();
        program->mTemplate = templateName;
        program->mTarget = target;
        program->mDefines = spirvTwinDefines(
            defines, capabilities, mode, full, uberMaterial || objectUvMask(templateName, defines).has_value());

        const auto begin = std::chrono::steady_clock::now();
        bool hit = true;
        // Returns the SPIR-V key; the hash names the program.
        const auto stage = [&](const char* extension, osg::Shader::Type type, SpirvStage spirvStage,
                               std::vector<std::uint32_t>& code, std::uint64_t& hash) -> std::optional<SpirvKey> {
            const std::string name = templateName + extension;
            std::optional<std::string> source = getUnifiedSource(name, program->mDefines, type);
            if (!source.has_value())
            {
                program->mLog += "no source for " + name;
                return std::nullopt;
            }
            importStateDefines(*source, program->mDefines);
            const std::string version = getSpirvCompilerVersion();
            hash = makeSpirvKey(spirvStage, target, *source, version).mHash;
            // Sources the preprocessor reads alike compile once.
            SpirvKey key{ hash };
            // Each source's token key persists beside the SPIR-V.
            const SpirvKey alias = makeSpirvKey(spirvStage, target, *source, version + " tokens");
            if (const auto stored = mSpirvCache->get(alias); stored.has_value() && stored->size() == 2)
                key.mHash = (*stored)[0] | static_cast<std::uint64_t>((*stored)[1]) << 32;
            else if (const std::optional<std::string> tokens = mSpirvCompiler->preprocess(spirvStage, target, *source))
            {
                key = makeSpirvKey(spirvStage, target, *tokens, version);
                const std::array<std::uint32_t, 2> words
                    = { static_cast<std::uint32_t>(key.mHash), static_cast<std::uint32_t>(key.mHash >> 32) };
                mSpirvCache->put(alias, words);
            }
            if (std::optional<std::vector<std::uint32_t>> stored = mSpirvCache->get(key))
            {
                code = std::move(*stored);
                return key;
            }
            std::unique_lock<std::mutex> stageLock(mSpirvMutex);
            mSpirvBuilt.wait(stageLock, [&] { return !mSpirvStages.contains(key.mHash); });
            if (std::optional<std::vector<std::uint32_t>> stored = mSpirvCache->get(key))
            {
                code = std::move(*stored);
                return key;
            }
            mSpirvStages.insert(key.mHash);
            const StageRelease release{ *this, key.mHash };
            stageLock.unlock();
            hit = false;
            const std::optional<SpirvResult> compiled = mSpirvCompiler->compile(spirvStage, target, *source, name);
            if (!compiled.has_value())
            {
                program->mLog += "no SPIR-V for " + name;
                return std::nullopt;
            }
            program->mLog += compiled->mLog;
            mSpirvCache->put(key, compiled->mCode);
            code = compiled->mCode;
            return key;
        };

        const bool vertex
            = stage(".vert", osg::Shader::VERTEX, SpirvStage::Vertex, program->mVertex, program->mVertexHash)
                  .has_value();
        const std::optional<SpirvKey> fragment = vertex
            ? stage(".frag", osg::Shader::FRAGMENT, SpirvStage::Fragment, program->mFragment, program->mFragmentHash)
            : std::nullopt;
        program->mMicroseconds
            = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - begin).count();
        program->mCacheHit = hit;
        if (fragment.has_value())
        {
            program->mFragmentCode = fragment->mHash;
            program->mFragmentConstants = spirvSpecializations(program->mFragment);
            return program;
        }

        Log(Debug::Error) << "No SPIR-V twin for " << templateName << ": " << program->mLog
                          << describeDefines(program->mDefines);
        return nullptr;
    }

    std::string stripComments(std::string_view source)
    {
        std::string out;
        out.reserve(source.size());
        std::size_t at = 0;
        while (at < source.size())
        {
            const char c = source[at];
            if (c == '/' && source.substr(at, 2) == "//")
                at = std::min(source.find('\n', at), source.size());
            else if (c == '/' && source.substr(at, 2) == "/*")
            {
                const std::size_t end = std::min(source.find("*/", at + 2), source.size());
                out.append(static_cast<std::size_t>(std::count(source.data() + at, source.data() + end, '\n')), '\n');
                at = std::min(end + 2, source.size());
            }
            else
            {
                if (c == '\n')
                    while (!out.empty() && (out.back() == ' ' || out.back() == '\t'))
                        out.pop_back();
                out.push_back(c);
                ++at;
            }
        }
        return out;
    }

    std::optional<std::string> ShaderManager::getSpirvSource(const SpirvProgram& program, SpirvStage stage)
    {
        const bool vertex = stage == SpirvStage::Vertex;
        std::optional<std::string> source = getUnifiedSource(program.mTemplate + (vertex ? ".vert" : ".frag"),
            program.mDefines, vertex ? osg::Shader::VERTEX : osg::Shader::FRAGMENT);
        if (!source.has_value())
            return std::nullopt;
        importStateDefines(*source, program.mDefines);
        const std::uint64_t hash = makeSpirvKey(stage, program.mTarget, *source, getSpirvCompilerVersion()).mHash;
        if (hash != (vertex ? program.mVertexHash : program.mFragmentHash))
            return std::nullopt;
        return stripComments(*source);
    }

    std::optional<ShaderManager::ProgramSource> ShaderManager::describeProgram(const osg::Program& program)
    {
        const auto* samplerProgram = dynamic_cast<const SamplerProgram*>(&program);
        if (samplerProgram == nullptr)
            return std::nullopt;
        // Stored keys never change, so they are copied unlocked.
        const MapKey* vertexKey = nullptr;
        const MapKey* fragmentKey = nullptr;
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            for (unsigned int i = 0; i < program.getNumShaders(); ++i)
            {
                const osg::Shader* shader = program.getShader(i);
                const auto key = mShaderKeys.find(shader);
                if (key == mShaderKeys.end())
                    continue;
                const std::string_view extension = Misc::getFileExtension(key->second->first);
                if (shader->getType() == osg::Shader::VERTEX && extension == "vert")
                    vertexKey = key->second;
                else if (shader->getType() == osg::Shader::FRAGMENT && extension == "frag")
                    fragmentKey = key->second;
            }
        }
        if (vertexKey == nullptr)
            return std::nullopt;
        ProgramSource source{ vertexKey->first, vertexKey->second, samplerProgram->getCapabilities() };
        source.mTemplate.erase(source.mTemplate.rfind('.'));
        // OpenGL may share a vertex shader built without the defines.
        if (fragmentKey != nullptr)
            source.mDefines.insert(fragmentKey->second.begin(), fragmentKey->second.end());
        return source;
    }

    std::optional<ShaderManager::SpirvRequest> ShaderManager::describeSpirv(const osg::Program& program,
        MaterialMode mode, SpirvTarget target, bool full, bool depthOnly, const DefineMap& stateDefines)
    {
        std::optional<ProgramSource> source = describeProgram(program);
        if (!source.has_value())
            return std::nullopt;
        DefineMap& defines = source->mDefines;
        for (const auto& [name, value] : stateDefines)
            defines[name] = value;
        if (depthOnly)
            applyDepthDefines(defines);
        // Its GL twin already made shared-UV materials uber.
        return SpirvRequest{ std::move(source->mTemplate), std::move(defines), source->mCapabilities, mode, target,
            full, false };
    }

    std::shared_ptr<const SpirvProgram> ShaderManager::getSpirvProgram(const osg::Program& program, MaterialMode mode,
        SpirvTarget target, bool full, bool depthOnly, const DefineMap& stateDefines)
    {
        const std::optional<SpirvRequest> request = describeSpirv(program, mode, target, full, depthOnly, stateDefines);
        return request.has_value() ? getSpirvProgram(*request) : nullptr;
    }

    const std::set<std::string, std::less<>>& ShaderManager::templateReads(const std::string& name)
    {
        const auto found = mTemplateReads.find(name);
        if (found != mTemplateReads.end())
            return found->second;
        std::set<std::string, std::less<>> reads;
        const auto templateIt = mShaderTemplates.find(name);
        if (templateIt != mShaderTemplates.end())
        {
            // The names parseDefines looks up.
            const std::string_view source = templateIt->second;
            for (std::size_t at = source.find('@'); at != std::string_view::npos; at = source.find('@', at + 1))
            {
                const std::size_t end = std::min(source.find_first_of(" \n\r()[].;,", at), source.size());
                reads.emplace(source.substr(at + 1, end - at - 1));
            }
        }
        return mTemplateReads.emplace(name, std::move(reads)).first->second;
    }

    bool ShaderManager::changedSince(const SpirvProgram& program, std::uint64_t generation) const
    {
        if (mAllChangedAt > generation)
            return true;
        const auto changedAfter = [&](const osg::Shader* shader) {
            const auto found = mChangedAt.find(shader);
            return found != mChangedAt.end() && found->second > generation;
        };
        for (const char* extension : { ".vert", ".frag" })
        {
            std::string name = program.mTemplate + extension;
            if (getRootPrefix(name).empty())
                name.insert(0, "compatibility/");
            const auto found = mShaders.find(std::pair<const std::string&, const DefineMap&>(name, program.mDefines));
            if (found == mShaders.end() || found->second == nullptr || changedAfter(found->second.get()))
                return true;
            const auto linked = mLinkedShaders.find(found->second);
            if (linked != mLinkedShaders.end()
                && std::any_of(linked->second.begin(), linked->second.end(),
                    [&](const osg::ref_ptr<osg::Shader>& module) { return changedAfter(module.get()); }))
                return true;
        }
        return false;
    }

    bool ShaderManager::twinChanged(const SpirvProgram& program, std::uint64_t generation)
    {
        const std::lock_guard<std::mutex> lock(mMutex);
        return changedSince(program, generation);
    }
#endif

    osg::ref_ptr<osg::Program> ShaderManager::cloneProgram(const osg::Program* src)
    {
        osg::ref_ptr<osg::Program> program = static_cast<osg::Program*>(src->clone(osg::CopyOp::SHALLOW_COPY));
        for (auto& [name, idx] : src->getUniformBlockBindingList())
            program->addBindUniformBlock(name, idx);
        return program;
    }

    ShaderManager::DefineMap ShaderManager::getGlobalDefines()
    {
        return DefineMap(mGlobalDefines);
    }

    void ShaderManager::setGlobalDefines(DefineMap& globalDefines)
    {
#ifdef OPENMW_USE_VULKAN
        // Twins bake the global defines; none compiles meanwhile.
        const std::unique_lock<std::mutex> spirvLock = lockIdleTwins();
#endif
        std::lock_guard<std::mutex> lock(mMutex);
        ++mCompileRevision;
#ifdef OPENMW_USE_VULKAN
        if (mSpirvCache != nullptr && mGlobalDefines == globalDefines)
            return;
        std::vector<std::string> changed;
        for (const auto& [name, value] : globalDefines)
        {
            const auto old = mGlobalDefines.find(name);
            if (old == mGlobalDefines.end() || old->second != value)
                changed.push_back(name);
        }
        for (const auto& [name, value] : mGlobalDefines)
            if (!globalDefines.contains(name))
                changed.push_back(name);
        const std::uint64_t generation = mDefineGeneration.fetch_add(1, std::memory_order_release) + 1;
#endif
        mGlobalDefines = globalDefines;
        ++mSourceGeneration;
#ifdef OPENMW_USE_VULKAN
        // No GL program links these; twins regenerate what they read.
        if (mSpirvCache != nullptr)
        {
            for (const auto& [key, shader] : mShaders)
            {
                if (shader == nullptr)
                    continue;
                const std::set<std::string, std::less<>>& reads = templateReads(key.first);
                // Local defines hide the global ones.
                if (std::any_of(changed.begin(), changed.end(),
                        [&](const std::string& name) { return reads.contains(name) && !key.second.contains(name); }))
                {
                    mStaleShaders.insert(shader.get());
                    mChangedAt[shader.get()] = generation;
                }
            }
            const auto stale = [&](const auto& entry) {
                return entry.second == nullptr || changedSince(*entry.second, generation - 1);
            };
            std::erase_if(mSpirvPrograms, stale);
            std::erase_if(mSpirvAliases, stale);
            return;
        }
        mStaleShaders.clear();
#endif
        // clear out linked dependencies - changing defines may make them obsolete
        for (const auto& [pair, program] : mPrograms)
        {
            for (unsigned int i = 0; i < program->getNumShaders();)
            {
                if (program->getShader(i) != pair.first && program->getShader(i) != pair.second)
                    program->removeShader(program->getShader(i));
                else
                    ++i;
            }
        }
        for (const auto& [key, shader] : mShaders)
        {
            std::string templateId = key.first;
            ShaderManager::DefineMap defines = key.second;
            if (shader == nullptr)
                // I'm not sure how to handle a shader that was already broken as there's no way to get a potential
                // replacement to the nodes that need it.
                continue;
            std::string shaderSource = mShaderTemplates[templateId];
            std::vector<std::string> linkedShaderNames;
            if (!createSourceFromTemplate(shaderSource, linkedShaderNames, templateId, defines))
                // We just broke the shader and there's no way to force existing objects back to fixed-function mode as
                // we would when creating the shader. If we put a nullptr in the shader map, we just lose the ability to
                // put a working one in later.
                continue;
            shader->setShaderSource(shaderSource);

            getLinkedShaders(shader, linkedShaderNames, defines);
        }
        for (const auto& [pair, program] : mPrograms)
        {
            addLinkedShaders(pair.first, program);
            addLinkedShaders(pair.second, program);
        }
    }

    void ShaderManager::releaseGLObjects(osg::State* state)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        ++mCompileRevision;
        for (const auto& [_, shader] : mShaders)
        {
            if (shader != nullptr)
                shader->releaseGLObjects(state);
        }
        for (const auto& [_, program] : mPrograms)
            program->releaseGLObjects(state);
    }

    bool ShaderManager::createSourceFromTemplate(std::string& source,
        std::vector<std::string>& linkedShaderTemplateNames, const std::string& templateName,
        const ShaderManager::DefineMap& defines)
    {
        return expandTemplate(source, linkedShaderTemplateNames, templateName, defines, mGlobalDefines);
    }

    void ShaderManager::getLinkedShaders(const osg::ref_ptr<osg::Shader>& shader,
        const std::vector<std::string>& linkedShaderNames, const DefineMap& defines, BuiltSources* built)
    {
        mLinkedShaders.erase(shader);
        if (linkedShaderNames.empty())
            return;

        for (auto& linkedShaderName : linkedShaderNames)
        {
            auto linkedShader = getShaderInternal(linkedShaderName, defines, shader->getType(), built);
            if (linkedShader)
                mLinkedShaders[shader].emplace_back(linkedShader);
        }
    }

    void ShaderManager::addLinkedShaders(osg::ref_ptr<osg::Shader> shader, osg::ref_ptr<osg::Program> program)
    {
        auto linkedIt = mLinkedShaders.find(shader);
        if (linkedIt != mLinkedShaders.end())
            for (const auto& linkedShader : linkedIt->second)
                program->addShader(linkedShader);
    }

    int ShaderManager::reserveGlobalTextureUnits(Slot slot, int count)
    {
        // TODO: Reuse units when count increase forces reallocation
        // TODO: Warn if trampling on the ~8 units needed by model textures
        auto unit = mReservedTextureUnitsBySlot[static_cast<int>(slot)];
        if (unit.index >= 0 && unit.count >= count)
            return unit.index;

        if (getAvailableTextureUnits() < count + 1)
            throw std::runtime_error("Can't reserve texture unit; no available units");
        mReservedTextureUnits += count;

        unit.index = mMaxTextureUnits - mReservedTextureUnits;
        unit.count = count;

        mReservedTextureUnitsBySlot[static_cast<int>(slot)] = unit;

        std::string_view slotDescr;
        switch (slot)
        {
            case Slot::OpaqueDepthTexture:
                slotDescr = "opaque depth texture";
                break;
            case Slot::OpaqueColorTexture:
                slotDescr = "opaque color texture";
                break;
            case Slot::SkyTexture:
                slotDescr = "sky RTT";
                break;
            case Slot::ShadowMaps:
                slotDescr = "shadow maps";
                break;
            default:
                slotDescr = "UNKNOWN";
        }
        if (unit.count == 1)
            Log(Debug::Info) << "Reserving texture unit for " << slotDescr << ": " << unit.index;
        else
            Log(Debug::Info) << "Reserving texture units for " << slotDescr << ": " << unit.index << ".."
                             << (unit.index + count - 1);

        return unit.index;
    }

    void ShaderManager::update(osgViewer::Viewer& viewer, const std::function<void()>& beforeReload)
    {
        mHotReloadManager->update(*this, viewer, beforeReload);
    }

    void ShaderManager::setHotReloadEnabled(bool value)
    {
        mHotReloadManager->mHotReloadEnabled = value;
    }

    void ShaderManager::triggerShaderReload()
    {
        mHotReloadManager->mTriggerReload = true;
    }

    ShaderManager::DefineMap getDefaultDefines()
    {
        ShaderManager::DefineMap defines = {
            { "gpuSkinning", "0" },
            { "autoNormalMap", "0" },
            { "autoSpecularMap", "0" },
            { "fallbackNormalMap", "0" },
            { "fallbackNormalMapIndex", "12" },
            { "fallbackNormalMapUV", "0" },
            { "fallbackNormalMapUnit", "0" },
            { "fallbackSpecularMap", "0" },
            { "fallbackSpecularMapIndex", "13" },
            { "fallbackSpecularMapUV", "0" },
            { "fallbackSpecularMapUnit", "0" },
            { "fallbackParallax", "0" },
            { "fallbackReconstructNormalZ", "0" },
            { "fallbackTangent", "0" },
            { "locationProfileAvailable", "1" },
            { "forcePPL", "0" },
            { "localShadowSlots", std::to_string(Vulkan::Bindings::sShadowSlots) },
            { "localWorldShadows", "0" },
            { "localWorldFaceSize", "256" },
            { "localWorldFaceTan", "1.032258" },
            { "clamp", "1" },
            { "preLightEnv", "0" },
            { "radialFog", "0" },
            { "exponentialFog", "0" },
            { "reverseZ", "0" },
            { "waterRefraction", "0" },
            { "classicFalloff", "1" },
            { "skyBlending", "0" },
            { "disableNormals", "1" },
            { "useGPUShader4", "0" },
            { "useOVR_multiview", "0" },
            { "distorionRTRatio", "0" },
            { "numViews", "1" },
            { "particle", "0" },
            { "particlePointLighting", "1" },
            { "gpuInstanced", "0" },
            { "gpuMaterial", "0" },
            { "gpuMaterialArray", "0" },
            { "gpuUber", "0" },
            { "gpuUvSets", "1" },
            { "gpuLegacyBindings", "1" },
            { "gpuArrayBindings", "0" },
            { "gpuBindlessBindings", "0" },
            { "bindlessSubgroups", "0" },
            { "legacyLightList", "1" },
            { "lightCullWrite", "0" },
            { "cullReason", "0" },
            { "bouncePass", "0" },
            { "gridSort", "0" },
            { "adjustCoverage", "0" },
            { "depthOnly", "0" },
            { "depthAlpha", "0" },
            { "ditherFade", "0" },
            { "cascadeBlocker", "0" },
            { "earlyBlockers", "0" },
            { "casterColour", "0" },
            { "groundcoverCaster", "0" },
            { "fadeBlend", "0" },
            { "fadeCover", "0" },
            { "orderIndependent", "0" },
            { "layerCoverage", "0" },
            { "layerDepth", "0" },
            { "layerInterlock", "0" },
            { "layerFront", "0" },
            { "layerDemote", "0" },
            { "waterSide", "0" },
            { "hizLevels", std::to_string(Vulkan::Bindings::sHizLevels) },
            { "ambientOcclusion", "0" },
            { "classicWeather", "0" },
            { "classicLighting", "0" },
            { "classicShadows", "0" },
            { "classicParticles", "0" },
            { "sunContact", "0" },
            { "pointContact", "0" },
            { "actorOcclusion", "0" },
            { "aerialPerspective", "0" },
            { "distantShadows", "0" },
            { "farShadows", "0" },
            { "volumetricFog", "0" },
            { "fogLights", "0" },
            { "fogInteriorGlow", "0.200" },
            { "fogGloom", "0" },
            { "cloudShadows", "0" },
            { "skyLight", "0" },
            { "backlitFoliage", "0" },
            { "specularAntialiasing", "0" },
            { "physicalFalloff", "0" },
            { "surfaceRelief", "0" },
            { "faceNormalCorrection", "0" },
            { "indirectLight", "0" },
            { "indirectLightValue", "0.0" },
            { "indirectOcclusion", "0" },
            { "sunVolume", "0" },
            { "skyVisibility", "0" },
            { "rainbow", "0" },
            { "waterCaustics", "0" },
            { "underwaterShafts", "0" },
            { "surfaceWeather", "0" },
            { "roofMap", "0" },
            { "rainRippleDetail", "0" },
            { "shadowTermView", "0" },
            { "giView", "0" },
            { "actorCapsules", std::to_string(Vulkan::Bindings::sAmbientCapsules) },
        };
        for (std::size_t i = 0; i < sMaterialMapCount; ++i)
        {
            const std::string name(sMaterialMapNames[i]);
            defines[name] = "0";
            defines[name + "Index"] = std::to_string(i);
        }
        return defines;
    }

    std::string classicFalloffDefine()
    {
        if (Diagnostics::runtime().mRendererEntry != "opengl")
            return "0";
        return Settings::shaders().mClassicFalloff ? "1" : "0";
    }

    void setClassicDefines(ShaderManager::DefineMap& defines)
    {
        const Settings::ClassicGroups classic = Settings::classicGroups();
        defines["classicWeather"] = classic.mWeather ? "1" : "0";
        defines["classicLighting"] = classic.mLighting ? "1" : "0";
        defines["classicShadows"] = classic.mShadows ? "1" : "0";
        defines["classicParticles"] = classic.mParticles ? "1" : "0";
    }

    void setShadingDefines(ShaderManager::DefineMap& defines)
    {
        const Settings::ShadersCategory& shaders = Settings::shaders();
        const Settings::EffectiveShading shading = Settings::effectiveShading();
        const auto flag = [](bool on) { return on ? "1" : "0"; };
        defines["forcePPL"] = flag(shaders.mForcePerPixelLighting);
        defines["clamp"] = flag(shaders.mClampLighting);
        defines["classicFalloff"] = classicFalloffDefine();
        defines["ambientOcclusion"] = flag(shading.mAmbientOcclusion);
        defines["actorOcclusion"] = flag(shading.mActorContactOcclusion);
        defines["specularAntialiasing"] = flag(shading.mSpecularAntialiasing);
        defines["physicalFalloff"] = flag(shading.mPhysicalFalloff);
        defines["faceNormalCorrection"] = flag(shading.mFaceNormalCorrection);
        defines["surfaceRelief"] = flag(shading.mSurfaceRelief > 0.f);
        defines["indirectLight"] = flag(shading.mIndirectLight > 0.f);
        defines["indirectLightValue"] = std::format("{:.3f}", shaders.mIndirectLight.get());
        // The voxel rays dim the ambient they find shut.
        defines["indirectOcclusion"] = flag(shading.mIndirectLight > 0.f);
    }

    void setWeatherDefines(ShaderManager::DefineMap& defines)
    {
        const Settings::EffectiveWeather weather = Settings::effectiveWeather();
        const auto flag = [](bool on) { return on ? "1" : "0"; };
        defines["aerialPerspective"] = flag(weather.mAerialPerspective);
        defines["volumetricFog"] = flag(weather.mVolumetricFog);
        defines["fogLights"] = flag(weather.mFogGlowRadius > 0.f);
        defines["fogInteriorGlow"] = std::format("{:.3f}", Settings::fog().mVolumetricFogInteriorGlow.get());
        defines["fogGloom"] = flag(weather.mFogHeight > 0.f || weather.mFogWisps > 0.f || weather.mFogSkyLight > 0.f
            || weather.mFogStorms > 0.f);
        defines["cloudShadows"] = flag(weather.mCloudShadows > 0.f);
        defines["skyLight"] = flag(weather.mSkyLight > 0.f);
        defines["backlitFoliage"] = flag(weather.mBacklitFoliage > 0.f);
        defines["skyVisibility"] = flag(weather.mSkyVisibility > 0.f);
        defines["rainbow"] = flag(weather.mRainbow > 0.f);
        defines["waterCaustics"] = flag(weather.mCaustics > 0.f);
        defines["underwaterShafts"] = flag(weather.mUnderwaterShafts > 0.f);
        defines["surfaceWeather"] = flag(weather.mSurfaceWeather > 0.f);
        // Puddles ring like the water.
        defines["rainRippleDetail"] = std::to_string(weather.mRainRippleDetail);
    }

    bool skyBlendingEnabled()
    {
        return Settings::fog().mSkyBlending || Settings::effectiveWeather().mAerialPerspective;
    }
}
