#include <components/misc/localmapbounds.hpp>

#include <array>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <stdexcept>

int main()
{
    int checks = 0;
    auto expect = [&](bool value, const char* description) {
        ++checks;
        if (!value)
            throw std::runtime_error(description);
    };
    const std::array<double, 6> room{ -4500, 500, -3500, -500, 4000, 1000 };
    auto grid = Misc::localMapGrid(room, 8192.0);
    expect(grid && *grid == std::pair{ 1, 1 }, "normal cave still renders one tile");
    expect(Misc::localMapGrid({ 0, 0, 0, 8192, 16384, 1 }, 8192.0) == std::pair{ 1, 2 },
        "exact tile boundaries do not add tiles");
    expect(Misc::localMapGrid({ 0, 0, 0, 8192.1, 16384, 1 }, 8192.0) == std::pair{ 2, 2 },
        "a genuine extra extent is not cropped");
    expect(Misc::localMapGrid({ 0, 0, 0, 32 * 8192, 32 * 8192, 1 }, 8192.0).has_value(),
        "1024 tile budget is accepted");
    expect(!Misc::localMapGrid({ 0, 0, 0, 33 * 8192, 32 * 8192, 1 }, 8192.0),
        "oversized product is rejected before allocation");
    expect(Misc::localMapGrid({ 0, 0, 0, 256 * 8192, 8192, 1 }, 8192.0).has_value(),
        "long narrow valid interior is preserved");
    expect(!Misc::localMapGrid({ 0, 0, 0, 257 * 8192, 8192, 1 }, 8192.0),
        "axis limit is enforced without clamping");

    // Exact little-endian float words from the malformed UNDERTOW reference.
    const std::uint32_t words[]{ 0x787e0e77, 0x001ad336, 0x0015dbb2 };
    float position[3];
    std::memcpy(position, words, sizeof position);
    expect(position[0] > 2e34f, "regression fixture decodes the real broken coordinate");
    expect(!Misc::localMapGrid({ -4500, 0, -3500, position[0], 4000, 1000 }, 8192.0),
        "real malformed coordinate cannot reach an integer cast or reserve");
    expect(!Misc::localMapGrid({ -4500, 0, -3500, 4000, 4000, position[0] }, 8192.0),
        "corrupt vertical bounds are also rejected");
    for (std::size_t axis = 0; axis < room.size(); ++axis)
    {
        auto malformed = room;
        malformed[axis] = std::numeric_limits<double>::quiet_NaN();
        expect(!Misc::localMapGrid(malformed, 8192.0), "NaN rejected in every bound component");
        malformed[axis] = std::numeric_limits<double>::infinity();
        expect(!Misc::localMapGrid(malformed, 8192.0), "infinity rejected in every bound component");
    }
    expect(!Misc::localMapGrid({ 0, 0, 0, 0, 10, 10 }, 8192.0), "zero width is rejected");
    expect(!Misc::localMapGrid({ 10, 0, 0, 0, 10, 10 }, 8192.0), "inverted bounds are rejected");
    expect(!Misc::localMapGrid(room, 0.0), "zero tile size is rejected");
    expect(!Misc::localMapGrid(room, -1.0), "negative tile size is rejected");
    expect(!Misc::localMapGrid(room, std::numeric_limits<double>::quiet_NaN()), "NaN tile size is rejected");
    expect(!Misc::localMapGrid(room, std::numeric_limits<double>::infinity()), "infinite tile size is rejected");
    expect(!Misc::localMapGrid(room, std::numeric_limits<double>::denorm_min()),
        "division overflow is rejected before float-to-int conversion");
    expect(Misc::localMapGrid({ 0, 0, 0, 0.001, 0.001, 0 }, 8192.0) == std::pair{ 1, 1 },
        "small planar geometry remains supported");
    expect(Misc::localMapGrid(room, 8192.0).has_value(), "valid request after failures still succeeds");
    expect(Misc::validLocalMapRenderGrid({ 32, 32 }, 256), "default resolution fits 64M pixel budget");
    expect(!Misc::validLocalMapRenderGrid({ 32, 32 }, 512), "high-resolution grid rejected before RTT allocation");
    expect(Misc::validLocalMapRenderGrid({ 64, 1 }, 256), "exact image axis limit accepted");
    expect(!Misc::validLocalMapRenderGrid({ 65, 1 }, 256), "image axis limit enforced before RTT allocation");
    expect(!Misc::validLocalMapRenderGrid({ 1, 1 }, 0), "zero resolution rejected");
    expect(!Misc::validLocalMapRenderGrid({ 1, 1 }, std::numeric_limits<int>::max()),
        "extreme resolution rejected before multiplication");
    std::cout << "PASS " << checks << " native map bounds regression checks\n";
}
