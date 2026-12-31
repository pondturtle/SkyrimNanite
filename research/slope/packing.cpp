#include "world/CgidGrassLoader.h"
#include "core/SgrsFormat.h"
#include <iostream>
#include <array>
#include <cmath>
#include <numbers>
#include <algorithm>
#include <cstdint>
#include <bit>
using namespace snan;
using U = uint32_t;
using V = std::array<double, 3>;
// Test layout only. No SGRS file is read or written.
struct Record {
    U px, py;
    float z;
    U packed;
};
static_assert(sizeof(Record) == 16);
constexpr double deg = 180 / std::numbers::pi;
struct Meter {
    uint64_t n{}, gt1{}, gt2{}, gt10{};
    double sum{}, peak{};
    void add(double d) {
        ++n;
        sum += d;
        peak = std::max(peak, d);
        gt1 += d > 1;
        gt2 += d > 2;
        gt10 += d > 10;
    }
    void show(const char* label) {
        std::cout << label << " n=" << n << " mean=" << sum / std::max(double(n), 1.) << " max=" << peak
                  << " >1/2/10=" << gt1 << "/" << gt2 << "/" << gt10 << "\n";
    }
};
double angle(const V& a, const V& b) {
    double u = 0, v = 0, t = 0;
    for (int j = 0; j < 3; ++j) {
        u += a[j] * a[j];
        v += b[j] * b[j];
        t += a[j] * b[j];
    }
    return std::acos(std::clamp(t / std::sqrt(u * v), -1., 1.)) * deg;
}
U fixed(float f) {
    return U(std::lround(double(f) * 16.)) & 0xffffffu;
}
double unpack(U p) {
    return (int((p & 0xffffffu) ^ 0x800000u) - 0x800000) / 16.;
}
U snorm(double f) {
    return U(std::lround(std::clamp(f, -1., 1.) * 127) + 128);
}
double component(U p) {
    return (double(p >> 24) - 128.) / 127.;
}
int wmain(int argc, wchar_t** argv) {
    if (argc != 2)
        return 2;
    Meter oldUp, newUp, oldX, newX, oldY, newY, positions, angleDelta;
    uint64_t skipped{}, files{};
    for (auto& f : std::filesystem::directory_iterator(argv[1])) {
        int x, y;
        std::string wn;
        if (!world::ParseCgidFilename(f.path(), wn, x, y) || wn != "Tamriel")
            continue;
        world::CgidCellGrass cell;
        if (!world::ParseCgidFile(f.path(), cell))
            return 3;
        ++files;
        for (auto& sh : cell.shapes)
            for (auto& i : sh.instances) {
                const auto& m = i.rotation;
                const auto& p = i.pos;
                V sourceX{m[0], m[3], m[6]}, sourceY{m[1], m[4], m[7]}, sourceZ{m[2], m[5], m[8]};
                if (m[8] < 0 || std::max(std::abs(double(p[0])), std::abs(double(p[1]))) > 524287.9375 ||
                    std::abs(m[2] * m[2] + m[5] * m[5] + m[8] * m[8] - 1.f) > .006f) {
                    ++skipped;
                    continue;
                }
                auto yaw = [](U a) { return double((a >> 8) & 255) * (2 * std::numbers::pi / 255); };
                auto old = yaw(PackGrassInstanceMeta(0, std::atan2(-m[1], m[0]), 1, 1));
                oldX.add(angle(sourceX, {std::cos(old), std::sin(old), 0}));
                oldY.add(angle(sourceY, {-std::sin(old), std::cos(old), 0}));
                oldUp.add(angle(sourceZ, {0, 0, 1}));
                // Octahedral coordinates of the upper hemisphere. Reconstruct the shortest
                // rotation from +Z to that normal, followed in local space by a twist.
                double norm = std::abs(m[2]) + std::abs(m[5]) + std::abs(m[8]);
                float twist = std::atan2(m[3] - m[1], m[0] + m[4]);
                auto packed = PackGrassInstanceMeta(0, twist, 1, 1);
                Record r{fixed(p[0]) | (snorm(m[2] / norm) << 24), fixed(p[1]) | (snorm(m[5] / norm) << 24),
                         p[2], packed};
                positions.add(std::hypot(unpack(r.px) - p[0], unpack(r.py) - p[1]));
                double a = component(r.px), b = component(r.py),
                       c = std::max(0., 1 - std::abs(a) - std::abs(b));
                double inv = 1 / std::sqrt(a * a + b * b + c * c);
                a *= inv;
                b *= inv;
                c *= inv;
                const double k = 1 / (1 + c), C = std::cos(yaw(r.packed)), S = std::sin(yaw(r.packed));
                V u{1 - a * a * k, -a * b * k, -a}, v{-a * b * k, 1 - b * b * k, -b}, q{}, t{};
                for (int j = 0; j < 3; ++j) {
                    q[j] = u[j] * C + v[j] * S;
                    t[j] = v[j] * C - u[j] * S;
                }
                newX.add(angle(sourceX, q));
                newY.add(angle(sourceY, t));
                newUp.add(angle(sourceZ, {a, b, c}));
                angleDelta.add(std::abs(std::remainder((old - yaw(r.packed)) * deg, 360.)));
            }
    }
    std::cout << "files=" << files << " skipped=" << skipped << " record=" << sizeof(Record) << "\n";
    oldUp.show("oldUp");
    newUp.show("newUp");
    oldX.show("oldX");
    newX.show("newX");
    oldY.show("oldY");
    newY.show("newY");
    positions.show("XY displacement");
    angleDelta.show("twist change");
    return skipped || !files ? 1 : 0;
}