#include "occlusiondiskcache.hpp"

#include <components/files/atomicwrite.hpp>
#include <components/files/hash.hpp>

// OSG can leave the Windows FAR macro referring to the now-undefined "far" keyword.
// Let zconf.h supply its own definition without changing it for other headers.
#ifdef _WIN32
#pragma push_macro("FAR")
#undef FAR
#endif
#include <zlib.h>
#ifdef _WIN32
#pragma pop_macro("FAR")
#endif

#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <utility>

namespace
{
    // Native-endian local cache. Bump when extraction rules, hash algorithm or byte layout change.
    // Supplemental meshes change the stored geometry. Directional areas are derived on load.
    constexpr std::string_view Magic = "OMWOCC01";
    constexpr std::size_t HashSize = 16;
    constexpr std::size_t MaxBytes = 256 * 1024 * 1024;
    constexpr std::size_t MaxEntries = 300000;
    constexpr std::size_t HeaderSize = Magic.size() + 2 * sizeof(std::uint32_t);
    constexpr std::size_t ChecksumSize = sizeof(std::uint32_t);
    static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);

    void requireValid(bool condition)
    {
        if (!condition)
            throw std::runtime_error("Invalid occlusion cache data");
    }

    std::uint32_t checksum(std::string_view bytes)
    {
        return static_cast<std::uint32_t>(
            ::crc32(0, reinterpret_cast<const Bytef*>(bytes.data()), static_cast<uInt>(bytes.size())));
    }

    std::string_view take(std::string_view& bytes, std::size_t count)
    {
        requireValid(count <= bytes.size());
        const std::string_view result = bytes.substr(0, count);
        bytes.remove_prefix(count);
        return result;
    }

    std::uint32_t readWord(std::string_view& bytes)
    {
        std::uint32_t value;
        std::memcpy(&value, take(bytes, sizeof(value)).data(), sizeof(value));
        return value;
    }

    void writeWord(std::string& bytes, std::uint32_t value)
    {
        bytes.append(reinterpret_cast<const char*>(&value), sizeof(value));
    }

    // Serialize only the coordinates and flags. Never persist OSG objects, padding or pointer values.
    template <std::size_t N>
    void readVertices(std::string_view& bytes, std::array<osg::Vec3f, N>& vertices)
    {
        for (auto& v : vertices)
        {
            constexpr std::size_t size = 3 * sizeof(float);
            std::memcpy(v.ptr(), take(bytes, size).data(), size);
            requireValid(std::isfinite(v.x()) && std::isfinite(v.y()) && std::isfinite(v.z()));
        }
    }

    template <std::size_t N>
    void writeVertices(std::string& bytes, const std::array<osg::Vec3f, N>& vertices)
    {
        for (const auto& v : vertices)
            bytes.append(reinterpret_cast<const char*>(v.ptr()), 3 * sizeof(float));
    }
}

namespace SceneUtil
{
    std::string occlusionFileHash(std::string_view name, std::istream& stream)
    {
        const auto hash = Files::getHash(name, stream);
        static_assert(sizeof(hash) == HashSize);
        return std::string(reinterpret_cast<const char*>(hash.data()), HashSize);
    }

    OcclusionDiskCache readOcclusionCache(
        const std::filesystem::path& path, bool directionalArea, bool supplementalMeshes)
    {
        if (!std::filesystem::exists(path))
            return {};
        std::ifstream input(path, std::ios::binary | std::ios::ate);
        input.exceptions(std::ios::failbit | std::ios::badbit);
        const std::streamoff size = input.tellg();
        requireValid(size >= static_cast<std::streamoff>(HeaderSize + ChecksumSize)
            && size <= static_cast<std::streamoff>(MaxBytes));
        input.seekg(0);
        std::string buffer(static_cast<std::size_t>(size), '\0');
        input.read(buffer.data(), static_cast<std::streamsize>(size));
        std::string_view bytes(buffer);
        std::string_view trailer = bytes.substr(bytes.size() - ChecksumSize);
        bytes.remove_suffix(ChecksumSize);
        const auto payload = bytes;
        if (take(bytes, Magic.size()) != Magic || readWord(bytes) != static_cast<std::uint32_t>(supplementalMeshes))
            return {};
        requireValid(checksum(payload) == readWord(trailer));
        const std::size_t count = readWord(bytes);
        requireValid(count <= MaxEntries && count <= bytes.size() / (HashSize + 2));

        OcclusionDiskCache result;
        result.reserve(count);
        for (std::size_t i = 0; i < count; ++i)
        {
            const std::string key(take(bytes, HashSize));
            const auto planes = static_cast<unsigned char>(take(bytes, 1).front());
            const auto triangles = static_cast<unsigned char>(take(bytes, 1).front());
            requireValid(planes <= OcclusionPlaneSet::MaxPlanes && triangles <= OcclusionPlaneSet::MaxSupplementalTriangles
                && (triangles == 0 || (supplementalMeshes && planes != 0)));

            osg::ref_ptr<OcclusionPlaneSet> entry;
            if (planes != 0)
            {
                entry = new OcclusionPlaneSet;
                entry->mFileHash = key;
                entry->mPlanes.resize(planes);
                for (auto& p : entry->mPlanes)
                {
                    const auto flags = static_cast<unsigned char>(take(bytes, 1).front());
                    requireValid(flags <= 3);
                    p.mHasSecondTriangle = (flags & 1) != 0;
                    p.mTwoSided = (flags & 2) != 0;
                    readVertices(bytes, p.mVertices);
                }
                entry->mSupplementalTriangles.resize(triangles);
                for (auto& t : entry->mSupplementalTriangles)
                {
                    const auto flags = static_cast<unsigned char>(take(bytes, 1).front());
                    requireValid(flags <= 1);
                    t.mTwoSided = flags != 0;
                    readVertices(bytes, t.mVertices);
                }
                if (directionalArea)
                    entry->computeDirectionalArea();
            }
            requireValid(result.emplace(key, std::move(entry)).second);
        }
        requireValid(bytes.empty());
        return result;
    }

    void writeOcclusionCache(
        const std::filesystem::path& path, const OcclusionDiskCache& entries, bool supplementalMeshes)
    {
        requireValid(entries.size() <= MaxEntries);
        std::size_t size = HeaderSize + ChecksumSize + entries.size() * (HashSize + 2);
        for (const auto& [key, entry] : entries)
        {
            requireValid(key.size() == HashSize);
            if (!entry)
                continue;
            requireValid(entry->mFileHash == key && !entry->mPlanes.empty()
                && entry->mPlanes.size() <= OcclusionPlaneSet::MaxPlanes
                && entry->mSupplementalTriangles.size() <= OcclusionPlaneSet::MaxSupplementalTriangles
                && (supplementalMeshes || entry->mSupplementalTriangles.empty()));
            size += entry->mPlanes.size() * (1 + 12 * sizeof(float))
                + entry->mSupplementalTriangles.size() * (1 + 9 * sizeof(float));
            requireValid(size <= MaxBytes);
        }

        std::string bytes;
        bytes.reserve(size);
        bytes.append(Magic);
        writeWord(bytes, static_cast<std::uint32_t>(supplementalMeshes));
        writeWord(bytes, static_cast<std::uint32_t>(entries.size()));
        for (const auto& [key, entry] : entries)
        {
            bytes.append(key);
            bytes.push_back(static_cast<char>(entry ? entry->mPlanes.size() : 0));
            bytes.push_back(static_cast<char>(entry ? entry->mSupplementalTriangles.size() : 0));
            if (!entry)
                continue;
            for (const auto& p : entry->mPlanes)
            {
                bytes.push_back(static_cast<char>((p.mHasSecondTriangle ? 1 : 0) | (p.mTwoSided ? 2 : 0)));
                writeVertices(bytes, p.mVertices);
            }
            for (const auto& t : entry->mSupplementalTriangles)
            {
                bytes.push_back(static_cast<char>(t.mTwoSided));
                writeVertices(bytes, t.mVertices);
            }
        }
        writeWord(bytes, checksum(bytes));
        requireValid(bytes.size() == size);
        if (path.has_parent_path())
            std::filesystem::create_directories(path.parent_path());
        Files::writeFileAtomically(path, bytes);
    }
}
