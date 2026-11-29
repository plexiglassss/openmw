#include "apps/openmw/localmapextraction.hpp"

#include <chrono>
#include <iostream>
#include <stdexcept>

namespace fs = std::filesystem;
using namespace OMW::LocalMapOutput;

namespace
{
    int checks = 0;
    void require(bool value, const char* message)
    {
        ++checks;
        if (!value)
            throw std::runtime_error(message);
    }

    void image(const fs::path& path)
    {
        // Complete 1x1 PNG fixture (not an OSG dependency or mocked filesystem).
        constexpr unsigned char png[] = {
            137,80,78,71,13,10,26,10,0,0,0,13,73,72,68,82,0,0,0,1,0,0,0,1,
            8,4,0,0,0,181,28,12,2,0,0,0,11,73,68,65,84,120,218,99,100,248,
            15,0,1,5,1,1,39,24,227,102,0,0,0,0,73,69,78,68,174,66,96,130
        };
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        output.write(reinterpret_cast<const char*>(png), sizeof(png));
        output.close();
        require(static_cast<bool>(output), "Cannot write PNG fixture");
    }

    void metadata(const fs::path& path, const std::string& id = "cell: alpha", int width = 1)
    {
        std::ofstream output(path, std::ios::trunc);
        output << "v: 2\nid: " << std::quoted(id)
               << "\nnA: 0\noX: 0\noY: 0\nwT: " << width
               << "\nhT: 1\ntS: 1\ntSc: 1\nmBnds:\n  min: [0, 0, 0]\n  max: [1, 1, 1]\n";
        output.close();
        require(static_cast<bool>(output), "Cannot write metadata fixture");
    }

    std::vector<unsigned char> bytes(const fs::path& path)
    {
        std::ifstream input(path, std::ios::binary);
        return { std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>() };
    }

    void writeBytes(const fs::path& path, const std::vector<unsigned char>& data)
    {
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        output.write(reinterpret_cast<const char*>(data.data()), data.size());
        output.close();
        require(static_cast<bool>(output), "Cannot write corrupt PNG negative control");
    }
}

int main()
{
    const fs::path root = fs::temp_directory_path()
        / ("awm-output-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    try
    {
        fs::create_directories(root / "staging");
        require(validDimensions(8192, 8192), "64M pixels must be allowed");
        require(!validDimensions(16384, 16384), "256M pixels must be rejected");
        require(!validDimensions(0, 1), "Empty image must be rejected");
        require(!validDimensions(1, 16385), "Oversized axis must be rejected");
        require(!validDimensions(UINT64_MAX, UINT64_MAX), "Overflowing product must be rejected");
        require(fileStem("cell: alpha") == "cell alpha", "File stem mapping changed");
        require(fileStem("a/b\\c:*?\"<>|") == "abc", "Unsafe filename characters survived");
        require(fileStem("...") == "_unnamed_cell_", "Invalid Windows basename survived");

        image(root / "map.png");
        require(pngDimensions(root / "map.png").has_value(), "Real PNG fixture rejected");
        const auto original = bytes(root / "map.png");
        auto missingImageData = original;
        missingImageData.erase(missingImageData.begin() + 33, missingImageData.end() - 12);
        writeBytes(root / "bad.png", missingImageData);
        require(!pngDimensions(root / "bad.png"), "IHDR+IEND without IDAT was accepted");
        auto corruptData = original;
        corruptData[45] ^= 1;
        writeBytes(root / "bad.png", corruptData);
        require(!pngDimensions(root / "bad.png"), "Corrupt middle IDAT data was accepted");
        corruptData = original;
        corruptData[41] ^= 255; // Bad zlib header, with an otherwise correct chunk CRC.
        const auto checksum = crc32(0, corruptData.data() + 37, 15);
        for (int i = 0; i < 4; ++i)
            corruptData[52 + i] = static_cast<unsigned char>(checksum >> (24 - 8 * i));
        writeBytes(root / "bad.png", corruptData);
        require(!pngDimensions(root / "bad.png"), "Invalid compressed data with valid CRC was accepted");
        require(!completeInterior(root, "map"), "Orphan PNG must not count as complete");
        metadata(root / "map.yaml");
        require(completeInterior(root, "map", "cell: alpha"), "Matching map pair rejected");
        require(!completeInterior(root, "map", "cell alpha"), "Raw ID collision was accepted");
        metadata(root / "map.yaml", "cell: alpha", 2);
        require(!completeInterior(root, "map"), "Mismatched PNG/YAML dimensions accepted");
        metadata(root / "map.yaml");
        fs::remove(root / "map.png");
        require(!completeInterior(root, "map"), "Orphan YAML must not count as complete");
        image(root / "map.png");
        fs::resize_file(root / "map.png", fs::file_size(root / "map.png") - 1);
        require(!completeInterior(root, "map"), "Truncated PNG was accepted");
        image(root / "map.png");
        std::ofstream(root / "map.yaml", std::ios::trunc) << "v: 2\nwT: 1\nhT: 1\ntS: 1\n";
        require(!completeInterior(root, "map"), "Incomplete metadata was accepted");

        image(root / "staging/map.png");
        metadata(root / "staging/map.yaml");
        publishInterior(root / "staging/map.png", root / "staging/map.yaml", root / "map.png", root / "map.yaml");
        require(completeInterior(root, "map", "cell: alpha"), "Published pair is not complete");
        require(!fs::exists(root / "staging/map.png") && !fs::exists(root / "staging/map.yaml"),
            "Publication left staged output behind");

        // Real rename failure after the image is replaced: no metadata commit
        // marker may survive and a subsequent resume must retry this map.
        image(root / "staging/map.png");
        bool failed = false;
        try
        {
            publishInterior(root / "staging/map.png", root / "staging/missing.yaml",
                root / "map.png", root / "map.yaml");
        }
        catch (const fs::filesystem_error&)
        {
            failed = true;
        }
        require(failed, "Missing staged metadata did not fail publication");
        require(!completeInterior(root, "map"), "Failed publication falsely remained complete");
        require(!fs::exists(root / "map.yaml"), "Old metadata survived an interrupted overwrite");

        fs::remove_all(root);
        std::cout << "PASS: " << checks << " native output checks\n";
        return 0;
    }
    catch (const std::exception& error)
    {
        std::error_code ignored;
        fs::remove_all(root, ignored);
        std::cerr << "FAIL after " << checks << " checks: " << error.what() << '\n';
        return 1;
    }
}
