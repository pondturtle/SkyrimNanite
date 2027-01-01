// Pass a probe DDS and the unmodified Community Shaders ShadowUpdate.cs.hlsl file.
// Runs an axis-aligned sweep in software, independent reference calculated in double.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d11.h>
#include <d3dcompiler.h>
#include <DDSTextureLoader.h>
#include <wrl/client.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <cmath>
#include <algorithm>
#include <vector>
#include <array>
#include <sstream>
using Microsoft::WRL::ComPtr;
using U=unsigned;
void check(bool v,const char* msg){if(!v)throw std::runtime_error(msg);}
void ok(HRESULT result){if(FAILED(result)){std::cerr<<"hr="<<std::hex<<U(result)<<std::dec<<'\n';throw std::runtime_error("D3D failed");}}
struct CB {float light[2],dz[2];U start;float pixel[2],weight,range[2],z[2];};
static_assert(sizeof(CB)==48);
int wmain(int argc,wchar_t**argv)try{
    check(argc==3,"validate path.dds ShadowUpdate.cs.hlsl");
    auto path=std::filesystem::path(argv[1]);
    std::vector<std::string> tokens;
    std::istringstream parser(path.stem().string());
    for(std::string s;std::getline(parser,s,'.');)tokens.push_back(s);
    bool standard=tokens.at(1)=="Terrain";
    check(tokens.size()==(standard?9:10)&&tokens[standard?2:1]=="HeightMap"&&path.extension()==".dds","wrong name");
    auto parse=[&](int i){return std::stoi(tokens.at(i));};
    int a=standard?3:2;
    CB data{{1,0},{-2,-2},0,{128,128},1,
        {standard?-262136.f:parse(6)*8.f,standard?262136.f:parse(7)*8.f},
        {parse(int(tokens.size())-2)*8.f,parse(int(tokens.size())-1)*8.f}};
    ComPtr<ID3D11Device>d;ComPtr<ID3D11DeviceContext> ctx;
    ok(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_WARP,nullptr,0,nullptr,0,D3D11_SDK_VERSION,&d,nullptr,&ctx));
    ComPtr<ID3D11Resource> src;ComPtr<ID3D11ShaderResourceView> view;
    ok(DirectX::CreateDDSTextureFromFile(d.Get(),argv[1],&src,&view));
    ComPtr<ID3D11Texture2D> tex;ok(src.As(&tex));
    D3D11_TEXTURE2D_DESC desc;tex->GetDesc(&desc);
    const U w=desc.Width,h=desc.Height;
    check(desc.Format==DXGI_FORMAT_R16_UNORM && desc.ArraySize==1 && desc.MipLevels==1,"DDS");
    check(w==U((parse(a+2)-parse(a)+1)*32)&&h==U((parse(a+3)-parse(a+1)+1)*32)&&data.z[1]>data.z[0],"extents");
    U caps{};ok(d->CheckFormatSupport(desc.Format,&caps));
    check((caps & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE)!=0,"not sampleable");
    ComPtr<ID3DBlob> code,msg;
    auto hr=D3DCompileFromFile(argv[2],nullptr,nullptr,"main","cs_5_0",D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&code,&msg);
    if(msg)std::cerr<<static_cast<const char*>(msg->GetBufferPointer());ok(hr);
    ComPtr<ID3D11ComputeShader> cs;ok(d->CreateComputeShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,&cs));
    desc.Format=DXGI_FORMAT_R16G16_UNORM;desc.BindFlags=D3D11_BIND_UNORDERED_ACCESS;
    ComPtr<ID3D11Texture2D> out,read;ok(d->CreateTexture2D(&desc,nullptr,&out));
    ComPtr<ID3D11UnorderedAccessView> uav;ok(d->CreateUnorderedAccessView(out.Get(),nullptr,&uav));
    desc.Usage=D3D11_USAGE_STAGING;desc.BindFlags=0;desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    ok(d->CreateTexture2D(&desc,nullptr,&read));
    D3D11_BUFFER_DESC b{};b.ByteWidth=sizeof(CB);b.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
    ComPtr<ID3D11Buffer> buf;ok(d->CreateBuffer(&b,nullptr,&buf));
    ctx->CSSetConstantBuffers(0,1,buf.GetAddressOf());ctx->CSSetShader(cs.Get(),nullptr,0);
    ctx->CSSetShaderResources(0,1,view.GetAddressOf());ctx->CSSetUnorderedAccessViews(0,1,uav.GetAddressOf(),nullptr);
    std::vector<uint16_t> samples(size_t(w)*h);
    std::ifstream f(path,std::ios::binary);
    check(bool(f.seekg(128).read(reinterpret_cast<char*>(samples.data()),samples.size()*2)),"truncated");
    std::cout<<path.filename().string()<<" "<<w<<"x"<<h<<" R16_UNORM => R16G16_UNORM\n";
    for(bool shallow:{false,true}){
        if(shallow){data.dz[0]=-.00011f;data.dz[1]=-.00031f;}
        for(data.start=0;data.start<w;data.start+=128){
            ctx->UpdateSubresource(buf.Get(),0,nullptr,&data,0,0);
            ctx->Dispatch(h,1,1);
        }
        ctx->CopyResource(read.Get(),out.Get());
        D3D11_MAPPED_SUBRESOURCE map{};ok(ctx->Map(read.Get(),0,D3D11_MAP_READ,0,&map));
        int maxDiff=0;size_t affected=0,bad=0;
        for(U j=0;j<h;j++){
            auto row=reinterpret_cast<const uint16_t*>(static_cast<const char*>(map.pData)+j*map.RowPitch);
            double best[2]{-2,-2};
            for(U i=0;i<w;i++){
                double z=data.range[0]+samples[j*w+i]/65535.*(data.range[1]-data.range[0]);
                double direct=(z-data.z[0])/(data.z[1]-data.z[0]);
                for(U k=0;k<2;k++){
                    best[k]=std::max(direct,best[k]+data.dz[k]);
                    int expect=int(std::lround(65535*std::clamp(best[k],0.,1.)));
                    int diff=std::abs(expect-int(row[2*i+k]));
                    maxDiff=std::max(maxDiff,diff);bad+=diff>(shallow?2:1);
                    affected+=best[k]>direct+.001;
                    // Next group reads the actual quantized UAV, isolating each dispatch.
                    if(i%128==127)best[k]=row[2*i+k]/65535.;
                }
            }
        }
        ctx->Unmap(read.Get(),0);
        std::cout<<(shallow?"sweep":"direct")<<" channels="<<size_t(w)*h*2<<" raised="<<affected<<" maxCodeError="<<maxDiff<<" failures="<<bad<<'\n';
        check(!bad,"shader mismatch");
    }
}catch(const std::exception& e){std::cerr<<e.what()<<"\n";return 1;}
