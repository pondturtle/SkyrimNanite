// Pass the resolved BSHeartland FormID in hex, then plugin paths in load order.
#include "world/EsmWorldScanner.h"
#include <algorithm>
#include <array>
#include <iostream>
#include <limits>
#include <vector>

int wmain(int argc, wchar_t** argv) try {
    if (argc < 3)
        return 2;
    std::vector<std::filesystem::path> plugins(argv + 2, argv + argc);
    const auto world = snan::world::ScanWorldspace(plugins, std::stoul(argv[1], nullptr, 16));
    if (world.instances.empty())
        return 3;
    int south = std::numeric_limits<int>::max();
    constexpr std::array sizes{4, 8, 16};
    std::array<size_t, sizes.size()> counts{};
    for (const auto& ref : world.instances) {
        south = std::min(south, int(ref.cellY));
        for (size_t i = 0; i < sizes.size(); ++i) {
            const int size = sizes[i];
            const int x = 24 / size * size, y = 28 / size * size;
            if (ref.cellX >= x && ref.cellX < x + size && ref.cellY >= y && ref.cellY < y + size)
                ++counts[i];
        }
    }
    std::cout << world.instances.size() << " placements, southernmost row " << south << "\n";
    for (size_t i = 0; i < sizes.size(); ++i)
        std::cout << "LOD " << sizes[i] << " placements in tower tile: " << counts[i] << "\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
