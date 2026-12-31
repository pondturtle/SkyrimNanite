#include "pipeline/DistantTextureAtlas.h"
#include <d3dcompiler.h>
#include <directxtk/DDSTextureLoader.h>
#include <iostream>
#include <fstream>
#include <algorithm>
#include <map>
#include <set>
#include <cmath>
using namespace snan;
using namespace snan::pipeline;
using U = unsigned;
void ok(HRESULT x) {
    if (FAILED(x))
        throw x;
}
struct Alpha {
    ComPtr<ID3D11Device> d;
    ComPtr<ID3D11DeviceContext> c;
    ComPtr<ID3D11ComputeShader> cs;
    Alpha() {
        ok(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d,
                             nullptr, &c));
        const char* src =
            "Texture2D<float4> t:register(t0);RWTexture2D<uint> a:register(u0);[numthreads(8,8,1)] void "
            "main(uint3 i:SV_DispatchThreadID){a[i.xy]=uint(t.Load(int3(i.xy,0)).a*255+.5);}";
        ComPtr<ID3DBlob> code, msg;
        ok(D3DCompile(src, strlen(src), nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &msg));
        ok(d->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &cs));
    }
    std::vector<uint8_t> read(const std::filesystem::path& p, U& w, U& h) {
        ComPtr<ID3D11Resource> res;
        ComPtr<ID3D11ShaderResourceView> view;
        ok(DirectX::CreateDDSTextureFromFile(d.Get(), p.c_str(), &res, &view));
        ComPtr<ID3D11Texture2D> t;
        ok(res.As(&t));
        D3D11_TEXTURE2D_DESC q{};
        t->GetDesc(&q);
        w = q.Width;
        h = q.Height;
        D3D11_TEXTURE2D_DESC a{
            w, h, 1, 1, DXGI_FORMAT_R32_UINT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS};
        ComPtr<ID3D11Texture2D> out, stage;
        ok(d->CreateTexture2D(&a, nullptr, &out));
        ComPtr<ID3D11UnorderedAccessView> u;
        ok(d->CreateUnorderedAccessView(out.Get(), nullptr, &u));
        a.Usage = D3D11_USAGE_STAGING;
        a.BindFlags = 0;
        a.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ok(d->CreateTexture2D(&a, nullptr, &stage));
        c->CSSetShader(cs.Get(), nullptr, 0);
        c->CSSetUnorderedAccessViews(0, 1, u.GetAddressOf(), nullptr);
        c->CSSetShaderResources(0, 1, view.GetAddressOf());
        c->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
        c->ClearState();
        c->CopyResource(stage.Get(), out.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        ok(c->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &m));
        std::vector<uint8_t> r(w * h);
        for (U j = 0; j < h; ++j) {
            auto line = (const U*)((char*)m.pData + j * m.RowPitch);
            for (U i = 0; i < w; ++i)
                r[j * w + i] = uint8_t(line[i]);
        }
        c->Unmap(stage.Get(), 0);
        return r;
    }
};
std::vector<uint8_t> bc3(const uint8_t* p, U n) {
    std::vector<uint8_t> r(n * n);
    for (U y = 0; y < n; y += 4)
        for (U x = 0; x < n; x += 4, p += 16) {
            U a[8] = {p[0], p[1], 0, 0, 0, 0, 0, 255}, d = a[0] > a[1] ? 7 : 5;
            for (U i = 1; i < d; ++i)
                a[i + 1] = ((d - i) * a[0] + i * a[1] + d / 2) / d;
            uint64_t bits = 0;
            memcpy(&bits, p + 2, 6);
            for (U j = 0; j < 16; ++j, bits >>= 3)
                r[(y + j / 4) * n + x + j % 4] = uint8_t(a[bits & 7]);
        }
    return r;
}
int main() try {
    SetEnvironmentVariableW(L"SNAN_ATLAS_WARP", L"1");
    SetEnvironmentVariableW(L"SNAN_ADAPTER", nullptr);
    std::ifstream in("leaf-input.tsv");
    std::ofstream f("leaf-results.tsv");
    std::map<std::string, std::set<U>> cuts;
    std::vector<std::string> paths, leaves;
    std::vector<std::pair<std::string, float>> tests;
    std::map<std::string, std::string> roots;
    for (std::string s; std::getline(in, s);) {
        auto t = s.find('\t'), u = s.find('\t', t + 1);
        auto k = s.substr(0, t);
        U cut = std::stoul(s.substr(t + 1, u - t - 1));
        if (!cuts.contains(k))
            paths.push_back(k);
        cuts[k].insert(cut);
        leaves.push_back(k);
        tests.emplace_back(k, cut / 255.f);
        roots[k] = s.substr(u + 1);
    }
    if (paths.empty())
        return 2;
    world::VirtualFileSystem vfs;
    std::set<std::string> seen;
    for (auto& [k, r] : roots)
        if (seen.insert(r).second)
            vfs.MountLooseRoot(std::filesystem::u8path(r));
    Alpha gpu;
    for (U size : {256, 512}) {
        AtlasOptions opt{.sliceSize = size,
                         .maxSlices = 4096,
                         .format = AtlasFormat::BC3,
                         .diffuseTests = tests,
                         .foliageUses = leaves,
                         .threads = 2};
        auto atlas = BakeDistantTextureAtlas(vfs, paths, opt);
        auto stride = atlas.pixels.size() / atlas.paths.size();
        std::cerr << size << " slices with fallback " << atlas.paths.size() << "\n";
        for (auto& k : paths) {
            auto slot = atlas.FindSlice(k);
            if (slot == 0 || slot >= atlas.paths.size())
                return 5;
            U w, h;
            auto src = gpu.read(std::filesystem::u8path(roots.at(k)) / std::filesystem::u8path(k), w, h);
            auto p = atlas.pixels.data() + slot * stride;
            for (U n = size; n >= 8; p += n * n, n /= 2) {
                auto mip = bc3(p, n);
                for (auto cut : cuts[k]) {
                    U orig = 0, common = 0, visible = 0;
                    for (auto a : mip)
                        visible += a >= cut;
                    for (U y = 0; y < h; ++y)
                        for (U x = 0; x < w; ++x)
                            if (src[y * w + x] >= cut) {
                                ++orig;
                                common += mip[(y * n / h) * n + x * n / w] >= cut;
                            }
                    double base = double(orig) / (w * h), area = double(visible) / (n * n),
                           isect = double(common) / (w * h);
                    f << k << '\t' << cut << '\t' << w << '\t' << h << '\t' << size << '\t' << n << '\t'
                      << base << '\t' << area << '\t' << isect << '\n';
                }
            }
            f.flush();
        }
    }
} catch (HRESULT x) {
    std::cerr << std::hex << U(x);
    return 3;
} catch (std::exception& e) {
    std::cerr << e.what();
    return 4;
}
