// Optional extension of grass_warp.cpp for CS v2.2.3 and dev.
// Copy the unmodified GrassCullingCS.hlsl to the root containing host Common/.
// cl /nologo /std:c++20 /EHsc /O2 pair.cpp d3d11.lib d3dcompiler.lib
// pair.exe path\to\NaniteGrass.hlsl path\to\GrassCullingCS.hlsl
#include "grass_warp.cpp"
struct Pair : Probe {
    ComPtr<ID3D11ComputeShader> host;
    void compileHost(const wchar_t* file) {
        ComPtr<ID3DBlob> code, msg;
        D3D_SHADER_MACRO defs[] = {{"CSHADER", "1"}, {}};
        HRESULT hr =
            D3DCompileFromFile(file, defs, D3D_COMPILE_STANDARD_FILE_INCLUDE, "CullGrassV3", "cs_5_0",
                               D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &msg);
        if (msg)
            std::cerr << (const char*)msg->GetBufferPointer() << '\n';
        check(hr);
        check(dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &host));
    }
    U hostCull(U d, float weight, bool excluded, bool tiers = false, float maxdist = 40000.f) {
        ctx->ClearState();
        ctx->CSSetShader(host.Get(), nullptr, 0);
        std::array<float, 76> cp{};
        if (excluded) {
            cp[0] = -1.f;
            cp[3] = 10000;
        }
        cp[25] = cp[30] = cp[32] = cp[36] = 1;
        cp[45] = 16;
        cp[46] = .03f;
        cp[47] = .15f;
        cp[48] = .4f;
        cp[49] = 2160;
        cp[50] = maxdist * maxdist;
        cp[51] = std::bit_cast<float>(1u);
        cp[52] = maxdist == 6000.f ? 999999.f : 40000.f;
        cp[53] = maxdist;
        cp[54] = 10;
        cp[55] = 1.e6f;
        cp[56] = .001f;
        cp[58] = 2048.f * 2048.f;
        cp[59] = 8;
        cp[60] = 3;
        cp[64] = 1;
        cp[67] = 6000;
        cp[68] = 4;
        cp[69] = .15f;
        cp[70] = 1;
        auto b0 = buffer(cp.data(), sizeof(cp), D3D11_BIND_CONSTANT_BUFFER, 0);
        ctx->CSSetConstantBuffers(0, 1, b0.GetAddressOf());
        U dispatch[] = {1, 1, 1, 0};
        auto b1 = buffer(dispatch, sizeof(dispatch), D3D11_BIND_CONSTANT_BUFFER, 0);
        ctx->CSSetConstantBuffers(1, 1, b1.GetAddressOf());
        U bucket[28] = {};
        bucket[0] = bucket[3] = bucket[4] = 1;
        bucket[7] = bucket[8] = bucket[9] = bits(160);
        bucket[10] = bits(1.f / weight);
        bucket[11] = bits(weight);
        bucket[12] = bucket[13] = bits(1);
        bucket[20] = bits(.5f);
        bucket[21] = bits(1);
        bucket[27] = 1;
        if (tiers)
            bucket[14] = bucket[15] = bits(1);
        srv(4, bucket, sizeof(bucket), sizeof(bucket));
        if (d % 32 || d < 8192 || d >= 49152)
            throw E_INVALIDARG;
        const U hx = d < 16384   ? 0x7000 + (d - 8192) / 8
                     : d < 32768 ? 0x7400 + (d - 16384) / 16
                                 : 0x7800 + (d - 32768) / 32;
        U raw[] = {hx, 0xffff0000u, (3u << 30) | (16384u << 15) | 16384u, 16384u};
        auto instances = buffer(raw, sizeof(raw), D3D11_BIND_SHADER_RESOURCE, 0, true);
        D3D11_SHADER_RESOURCE_VIEW_DESC rd{};
        rd.Format = DXGI_FORMAT_R32_TYPELESS;
        rd.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
        rd.BufferEx.NumElements = 4;
        rd.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
        ComPtr<ID3D11ShaderResourceView> inst;
        check(dev->CreateShaderResourceView(instances.Get(), &rd, &inst));
        ctx->CSSetShaderResources(0, 1, inst.GetAddressOf());
        U grp[] = {0, 0, 0, 0, 0, 1}, zero[] = {0, 0};
        srv(1, grp, 24, 24);
        srv(3, zero, 8, 8);
        auto args = out(0, 0), dst = out(1, 0), md = out(2, 0), fd = out(3, 0);
        ctx->Dispatch(1, 1, 1);
        ctx->ClearState();
        U count = 0;
        for (U i = 0; i < 6; i++)
            count += read(args.Get(), 1 + 5 * i);
        return count;
    }
};
int wmain(int argc, wchar_t** argv) try {
    if (argc != 3)
        return 2;
    Pair p;
    p.compile(argv[1], false);
    p.compileHost(argv[2]);
    int failures = 0;
    for (U d : {16384, 18432, 19968, 24576, 32768, 34816, 38912, 40000, 41088, 41312, 47104}) {
        auto a = p.hostCull(d, 1, false), b = p.hostCull(d, 2, false), rej = p.hostCull(d, 1, true),
             t = p.hostCull(d, 1, false, true);
        auto n = p.run(float(d), false, 0, 20000), lim = p.run(float(d), false, 40000, 20000),
             blocked = p.run(float(d), true, 40000, 20000);
        std::cout << "d=" << d << " CS1=" << a << " CS2=" << b << " tiers=" << t << " control=" << rej
                  << " NaniteHigh=" << n << " withLimit=" << lim << " marked=" << blocked << "\n";
        if (rej || lim != n || (d >= 40000 && (a || b || t)) || (d >= 47000 && n) ||
            (d < 20000 && (!a || !n || blocked)))
            ++failures;
    }
    for (bool stats : {false, true}) {
        p.compile(argv[1], stats);
        for (U d : {8192, 10240, 16384, 18432, 19968, 24576}) {
            bool valid =
                p.hostCull(d, 1, false) && !p.hostCull(d, 1, false, false, 6000.f) &&
                !p.run(float(d), true, 0, 20000) && p.run(float(d), true, 4096, 20000, false, false) &&
                p.run(float(d), false, 0, 20000) && p.run(float(d), false, 40000, 20000, false, false);
            if (!valid)
                ++failures;
            std::cout << "stats=" << stats << " d=" << d << " CS40=" << p.hostCull(d, 1, false)
                      << " CS6=" << p.hostCull(d, 1, false, false, 6000.f)
                      << " markedAuto0=" << p.run(float(d), true, 0, 20000)
                      << " markedManual4=" << p.run(float(d), true, 4096, 20000, false, false)
                      << " unmarkedAuto0=" << p.run(float(d), false, 0, 20000)
                      << " unmarkedManual40=" << p.run(float(d), false, 40000, 20000, false, false) << "\n";
        }
    }
    std::cout << "Paired synthetic checks: failures=" << failures << "\n";
    return failures ? 1 : 0;
} catch (HRESULT hr) {
    std::cerr << "D3D error " << std::hex << unsigned(hr) << '\n';
    return 2;
}
