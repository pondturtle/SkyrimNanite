#include <NifFile.hpp>
#include "world/BsaReader.h"
#include <vector>
#include <iostream>
#include <fstream>
#include <sstream>
#include <algorithm>
#include <cmath>
using namespace snan;
int wmain(int argc, wchar_t** argv) {
    if (argc != 2)
        return 2;
    world::BsaReader reader(argv[1]);
    for (int n : {4, 8, 16}) {
        int x = 24 / n * n, y = 28 / n * n;
        std::string rel = "meshes\\terrain\\bsheartland\\objects\\bsheartland." + std::to_string(n) + "." +
                          std::to_string(x) + "." + std::to_string(y) + ".bto";
        std::vector<uint8_t> b;
        if (!reader.ReadFile(rel, b))
            return 2;
        std::istringstream input(std::string((const char*)b.data(), b.size()));
        nifly::NifFile nf;
        if (nf.Load(input))
            return 3;
        std::cout << rel << " shapes=" << nf.GetShapes().size() << "\n";
        unsigned count = 0;
        float top = -1e9, wx = 0, wy = 0;
        for (auto shape : nf.GetShapes()) {
            std::vector<nifly::Vector3> v;
            if (!nf.GetVertsForShape(shape, v))
                continue;
            for (auto pos : v) {
                pos = shape->transform.ApplyTransform(pos);
                if (std::floor(pos.x / 4096.f) == 24 && std::floor(pos.y / 4096.f) == 28 && pos.z > -9000.f) {
                    ++count;
                    if (pos.z > top) {
                        top = pos.z;
                        wx = pos.x;
                        wy = pos.y;
                    }
                }
            }
        }
        std::cout << "top=" << top << " x=" << wx << " y=" << wy << " points=" << count << "\n";
    }
    return 0;
}
