// An asset-free control for the default-base choice, independent of CS runtime setup.
#include "pipeline/VirtualTerrainMaterials.h"
#include <algorithm>
#include <iostream>
#include <stdexcept>
using namespace snan;
using namespace snan::pipeline;

void require(bool ok) {
    if (!ok) throw std::runtime_error("unexpected terrain binding");
}

int main() try {
    world::LandSurface land;
    land.materials.emplace();
    auto& tile = land.tiles[{0, 0}];
    for (auto& sample : tile.samples) {
        sample.height = 32768;
        sample.normal = {0, 0, 127};
    }
    const auto geometry = world::BuildVirtualTerrain(land, 60, 1);
    SnanTextureAtlas diffuse, normal;
    diffuse.sliceSize = normal.sliceSize = 8;
    normal.kind = AtlasKind::Normal;
    diffuse.paths = {"", "textures\\landscape\\dirt02.dds", "textures\\pbr\\landscape\\dirt02.dds"};
    normal.paths = {"", "textures\\pbr\\landscape\\dirt02_n.dds"};
    diffuse.pixels.resize(diffuse.TexelBytes());
    normal.pixels.resize(normal.TexelBytes(), 128);
    auto stride = diffuse.pixels.size() / diffuse.paths.size();
    std::fill_n(diffuse.pixels.begin() + stride, stride, 40);
    std::fill_n(diffuse.pixels.begin() + 2 * stride, stride, 180);
    // Two quadrants without BTXT, two with the PBR material explicitly assigned.
    land.diffuse[1] = diffuse.paths[2];
    land.materials->normal[1] = normal.paths[1];
    tile.quads[2].layers[0] = tile.quads[3].layers[0] = 1;
    auto inspect = [&](bool overrideBase) {
        TerrainMaterialStats stats;
        auto baked = BuildTerrainMaterials(land, geometry, diffuse, normal, stats);
        const auto& page = baked.pages.at(0);
        TerrainPaint paint;
        require(page.Decode(paint));
        require(stats.missing == (overrideBase ? 0u : 2u));
        for (int q = 0; q < 4; ++q) {
            const bool pbr = q >= 2 || overrideBase;
            auto id = paint.quads[q].palette[0];
            require((id & 4095u) == (pbr ? 2u : 1u));
            require(((id >> 12) & 4095u) == (pbr ? 1u : 0u));
            auto c = page.color[(4 + 8 * (q / 2)) * 17 + 4 + 8 * (q % 2)];
            require((c & 255) == (pbr ? 180u : 40u));
        }
        std::cout << (overrideBase ? "control" : "baseline") << " fallback=" << stats.missing
                  << " sw=" << (page.color[72] & 255) << " nw=" << (page.color[208] & 255) << '\n';
    };
    inspect(false);
    // Simulate only the verified default assignment. Leave explicit materials unchanged.
    for (auto& q : tile.quads) if (!q.layers[0]) q.layers[0] = 1;
    inspect(true);
    std::cout << "PASS\n";
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
