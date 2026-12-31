// Standalone Windows SDK regression probe for SkyrimNanite 0.4.2 (pair.cpp runs the current tests).
// A single root, permissive frustum, no Hi-Z, no cards, no history.
// Read the indexed draw's InstanceCount, independently of stats instrumentation.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <array>
#include <bit>
#include <cstdint>
#include <iostream>
#include <stdexcept>
using Microsoft::WRL::ComPtr;
using U = std::uint32_t;
U bits(float v) {
    return std::bit_cast<U>(v);
}
void check(HRESULT hr) {
    if (FAILED(hr))
        throw hr;
}
struct Probe {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11ComputeShader> cs;
    Probe() {
        D3D_FEATURE_LEVEL got{};
        check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                &dev, &got, &ctx));
        if (got < D3D_FEATURE_LEVEL_11_0)
            throw E_FAIL;
    }
    void compile(const wchar_t* file, bool stats) {
        D3D_SHADER_MACRO defs[] = {{"NANITE_INDEXED", "1"}, {"GRASS_STATS", stats ? "1" : "0"}, {}};
        ComPtr<ID3DBlob> code, msg;
        HRESULT hr =
            D3DCompileFromFile(file, defs, D3D_COMPILE_STANDARD_FILE_INCLUDE, "CSGrassCull", "cs_5_0",
                               D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &msg);
        if (msg)
            std::cerr << (const char*)msg->GetBufferPointer() << '\n';
        check(hr);
        cs.Reset();
        check(dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &cs));
    }
    ComPtr<ID3D11Buffer> buffer(const void* data, U size, U bind, U stride, bool raw = false) {
        D3D11_BUFFER_DESC d{};
        d.ByteWidth = size;
        d.BindFlags = bind;
        d.StructureByteStride = stride;
        d.MiscFlags = raw ? D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS
                          : (stride ? D3D11_RESOURCE_MISC_BUFFER_STRUCTURED : 0);
        D3D11_SUBRESOURCE_DATA init{};
        init.pSysMem = data;
        ComPtr<ID3D11Buffer> b;
        check(dev->CreateBuffer(&d, &init, &b));
        return b;
    }
    void srv(U slot, const void* data, U size, U stride) {
        auto b = buffer(data, size, D3D11_BIND_SHADER_RESOURCE, stride);
        ComPtr<ID3D11ShaderResourceView> view;
        check(dev->CreateShaderResourceView(b.Get(), nullptr, &view));
        ctx->CSSetShaderResources(slot, 1, view.GetAddressOf());
    }
    ComPtr<ID3D11Buffer> out(U slot, U stride) {
        std::array<U, 64> zeros{};
        auto b = buffer(zeros.data(), sizeof(zeros), D3D11_BIND_UNORDERED_ACCESS, stride, !stride);
        D3D11_UNORDERED_ACCESS_VIEW_DESC d{};
        d.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        d.Format = stride ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_TYPELESS;
        d.Buffer.NumElements = sizeof(zeros) / (stride ? stride : 4u);
        if (!stride)
            d.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
        ComPtr<ID3D11UnorderedAccessView> v;
        check(dev->CreateUnorderedAccessView(b.Get(), &d, &v));
        ctx->CSSetUnorderedAccessViews(slot, 1, v.GetAddressOf(), nullptr);
        return b;
    }
    U read(ID3D11Buffer* b, U word) {
        D3D11_BUFFER_DESC desc{};
        b->GetDesc(&desc);
        desc.BindFlags = desc.MiscFlags = desc.StructureByteStride = 0;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Buffer> copy;
        check(dev->CreateBuffer(&desc, nullptr, &copy));
        ctx->CopyResource(copy.Get(), b);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        check(ctx->Map(copy.Get(), 0, D3D11_MAP_READ, 0, &mapped));
        U value = static_cast<U*>(mapped.pData)[word];
        ctx->Unmap(copy.Get(), 0);
        return value;
    }
    U run(float distance, bool excluded, float limit, float fullDistance, bool behind = false,
          bool autolimit = true) {
        ctx->ClearState();
        ctx->CSSetShader(cs.Get(), nullptr, 0);
        std::array<U, 256> frame{};
        for (int i = 0; i < 4; i++)
            frame[5 * i] = bits(1.f);
        if (behind) {
            frame[32] = bits(-1.f);
            frame[35] = bits(-10000.f);
        }
        frame[59] = bits(1.f);
        frame[62] = bits(1920.f);
        frame[63] = bits(1080.f);
        auto b0 = buffer(frame.data(), sizeof(frame), D3D11_BIND_CONSTANT_BUFFER, 0);
        ctx->CSSetConstantBuffers(0, 1, b0.GetAddressOf());
        std::array<U, 52> grass{};
        grass[0] = bits(47000.f);
        grass[1] = bits(32900.f);
        grass[2] = bits(limit);
        grass[3] = 1;
        grass[4] = 64;
        grass[6] = 1;
        grass[7] = 1;
        grass[12] = bits(fullDistance);
        auto b3 = buffer(grass.data(), sizeof(grass), D3D11_BIND_CONSTANT_BUFFER, 0);
        ctx->CSSetConstantBuffers(3, 1, b3.GetAddressOf());
        if (autolimit && limit > 0.f) {
            U liveCB[4] = {bits(limit), 0, 0x534E4752u, U(autolimit)};
            auto ncb = buffer(liveCB, sizeof(liveCB), D3D11_BIND_CONSTANT_BUFFER, 0);
            ctx->CSSetConstantBuffers(13, 1, ncb.GetAddressOf());
        }
        const U cell = 128u * 256u + 128u + U(distance / 4096.f);
        U instance[] = {bits(distance), 0, 0, 0xaa600000};
        std::array<U, 13> mesh{};
        mesh[2] = bits(0.5f);
        mesh[4] = 1;
        mesh[5] = bits(160.f);
        mesh[6] = 1;
        U desc[] = {0, 1, cell, (16384u << 16) | 3200u, 0, 1, 3, 0};
        std::array<U, 2048> mask{};
        mask.fill(~0u);
        if (excluded)
            mask[cell / 32] &= ~(1u << (cell % 32));
        srv(0, instance, sizeof(instance), 16);
        srv(1, mesh.data(), sizeof(mesh), 52);
        srv(2, desc, sizeof(desc), 16);
        srv(7, mask.data(), sizeof(mask), 4);
        auto visible = out(0, 4), stats = out(1, 0), args = out(2, 0), cards = out(3, 8);
        ctx->Dispatch(1, 1, 1);
        ctx->ClearState();
        return read(args.Get(), 1);
    }
};
