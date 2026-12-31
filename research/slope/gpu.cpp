#define wmain census_main
#include "packing.cpp"
#undef wmain
#include "../overlap/grass_warp.cpp"
#include <random>
int main() try {
    constexpr unsigned n = 65536;
    std::vector<Record> rows;
    struct Ref {
        V x, y, z, p;
    };
    std::vector<Ref> truth;
    std::mt19937 rng(31);
    auto rand01 = [&]() { return double(rng()) / 4294967296.; };
    for (unsigned i = 0; i < n; ++i) {
        double tx = rand01() * 2 * std::numbers::pi, sz = i < 8 ? (i % 2 ? 1. : 0.) : rand01();
        double a = std::sqrt(1 - sz * sz) * std::cos(tx), b = std::sqrt(1 - sz * sz) * std::sin(tx);
        double tw = (rand01() - .5) * 2 * std::numbers::pi;
        double C = std::cos(tw), S = std::sin(tw);
        // Rodrigues's formula, generated in double precision independently of the shader.
        double x = -std::sin(tx), y = std::cos(tx), t = std::sqrt(1 - sz * sz);
        V u{sz + x * x * (1 - sz), x * y * (1 - sz), -y * t},
            v{x * y * (1 - sz), sz + y * y * (1 - sz), x * t}, q{}, r{};
        for (int j = 0; j < 3; ++j) {
            q[j] = u[j] * C + v[j] * S;
            r[j] = v[j] * C - u[j] * S;
        }
        double norm = std::abs(a) + std::abs(b) + sz;
        float px = float((rand01() - .5) * 1048575), py = float((rand01() - .5) * 1048575),
              pz = float(i) - 30000;
        if (i == 0) {
            px = -524288;
            py = 524287.9375f;
        }
        float yaw = std::atan2(float(q[1] - r[0]), float(q[0] + r[1]));
        rows.push_back({fixed(px) | (snorm(a / norm) << 24), fixed(py) | (snorm(b / norm) << 24), pz,
                        PackGrassInstanceMeta(42, yaw, 1, 1)});
        truth.push_back({q, r, {a, b, sz}, {px, py, pz}});
    }
    Probe p;
    ComPtr<ID3DBlob> code, msg;
    HRESULT hr =
        D3DCompileFromFile(L"tilt.hlsl", nullptr, nullptr, "main", "cs_5_0",
                           D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &msg);
    if (msg)
        std::cerr << (const char*)msg->GetBufferPointer();
    check(hr);
    check(p.dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &p.cs));
    p.ctx->CSSetShader(p.cs.Get(), nullptr, 0);
    p.srv(0, rows.data(), n * 16, 16);
    D3D11_BUFFER_DESC d{
        n * 48, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
        16};
    ComPtr<ID3D11Buffer> out, stage;
    check(p.dev->CreateBuffer(&d, nullptr, &out));
    ComPtr<ID3D11UnorderedAccessView> dest;
    check(p.dev->CreateUnorderedAccessView(out.Get(), nullptr, &dest));
    p.ctx->CSSetUnorderedAccessViews(0, 1, dest.GetAddressOf(), nullptr);
    p.ctx->Dispatch(n / 64, 1, 1);
    p.ctx->ClearState();
    d.Usage = D3D11_USAGE_STAGING;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.BindFlags = d.MiscFlags = d.StructureByteStride = 0;
    check(p.dev->CreateBuffer(&d, nullptr, &stage));
    p.ctx->CopyResource(stage.Get(), out.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    check(p.ctx->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &mapped));
    Meter X, Y, Z, pos;
    for (size_t i = 0; i < n; ++i) {
        auto f = static_cast<float*>(mapped.pData) + 12 * i;
        for (unsigned k = 0; k < 12; ++k)
            if (!std::isfinite(f[k]))
                return 4;
        X.add(angle({f[0], f[1], f[2]}, truth[i].x));
        Y.add(angle({f[4], f[5], f[6]}, truth[i].y));
        Z.add(angle({f[8], f[9], f[10]}, truth[i].z));
        pos.add(std::hypot(f[3] - truth[i].p[0], f[7] - truth[i].p[1]));
        if (f[11] != truth[i].p[2])
            return 3;
    }
    p.ctx->Unmap(stage.Get(), 0);
    X.show("x");
    Y.show("y");
    Z.show("up");
    pos.show("xy units");
    return X.peak > 1.5 || Y.peak > 1.5 || Z.peak > 1 || pos.peak > .045;
} catch (HRESULT hr) {
    std::cerr << std::hex << unsigned(hr);
    return 2;
}