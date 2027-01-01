// Lab probe, C++23, SkyrimNaniteWorldLib. Writes one loose test DDS to a NEW directory.
// No automatic installation. Never point the output at a game or mod directory.
#include "world/VirtualTerrain.h"
#include "world/TerrainShadow.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <set>
#include <stdexcept>
using namespace snan::world;
namespace fs = std::filesystem;
using U = uint32_t;
struct Raster {
    int w=128,s=128,e=-129,n=-129,lo=32768,hi=-32768;
    U width{},height{};
    std::vector<uint16_t> pixel;
    std::string name(const std::string& id, bool custom) const {
        if(id.empty()||id.size()>80 || id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789")!=std::string::npos)
            throw std::invalid_argument("unsafe EDID");
        return std::format("{}{}.HeightMap.{}.{}.{}.{}{}.{}.{}.dds",id,custom?"":".Terrain",w,s,e,n,custom?".-32767.32768":"",lo,hi);
    }
};
Raster raster(const VirtualTerrain& vt){
    Raster r;
    std::set<LandCoord> occupied;
    for(const auto& p:vt.pages){
        if(p.x < -128 || p.x>=128 || p.y< -128 || p.y>=128 || !occupied.emplace(p.x,p.y).second)
            throw std::invalid_argument("duplicate/out of range");
        r.w=std::min(r.w,p.x); r.s=std::min(r.s,p.y);
        r.e=std::max(r.e,p.x); r.n=std::max(r.n,p.y);
    }
    if(occupied.empty()||occupied.size()!=size_t(r.e-r.w+1)*(r.n-r.s+1)) throw std::invalid_argument("sparse/empty extent");
    r.width=32*(r.e-r.w+1); r.height=32*(r.n-r.s+1);
    r.pixel.resize(size_t(r.width)*r.height);
    for(const auto& p:vt.pages) for(U v=0;v<32;v++) for(U u=0;u<32;u++){
        const auto code=p.samples[33*v+u].height;
        if(!code || (code&3)) throw std::invalid_argument("invalid or fractional Z, no rounding policy");
        int z=(int(code)-32768)/4;
        U i=32*(p.x-r.w)+u,j=r.height-1-(32*(p.y-r.s)+v);
        r.pixel[size_t(j)*r.width+i]=uint16_t(z+32767);
        r.lo=std::min(r.lo,z); r.hi=std::max(r.hi,z);
    }
    if(r.lo>=r.hi)throw std::invalid_argument("flat range");
    return r;
}
void save(const Raster& r, const fs::path& out,const std::string& id,bool custom){
    auto file=out/r.name(id,custom);
    if(!fs::create_directory(out))throw std::runtime_error("need a new output directory");
    // Classic little endian DDS L16, one 2D image, tightly packed with pitch.
    std::array<U,32> h{0x20534444,124,0x100f,r.height,r.width,2*r.width};
    h[19]=32;h[20]=0x20000;h[22]=16;h[23]=65535;h[27]=0x1000;
    std::ofstream f;
    f.exceptions(std::ios::failbit|std::ios::badbit);
    f.open(file,std::ios::out|std::ios::binary|std::ios::noreplace);
    f.write(reinterpret_cast<const char*>(h.data()),sizeof(h));
    f.write(reinterpret_cast<const char*>(r.pixel.data()),r.pixel.size()*2);
    f.close();
    std::cout<<file.filename().string()<<" "<<r.width<<"x"<<r.height<<"\n";
}
void test(bool cond){if(!cond)throw std::runtime_error("test failure");}
VirtualTerrain synthetic(){
    LandSurface land;
    for(int y=1;y<=2;y++)for(int x=-2;x<=2;x++){
        auto& t=land.tiles[{x,y}];
        for(int v=0;v<=32;v++)for(int u=0;u<=32;u++){
            int z=3*(x*32+u)+7*(y*32+v)-400;
            t.samples[v*33+u].height=uint16_t(32768+4*z);
            t.samples[v*33+u].normal={0,0,127};
        }
    }
    auto a=BuildVirtualTerrain(land,60,1);
    auto r=raster(a);
    test(r.width==160 && r.height==64);
    test(r.name("Probe",false)=="Probe.Terrain.HeightMap.-2.1.2.2.-368.550.dds");
    test(r.name("Probe",true)=="Probe.HeightMap.-2.1.2.2.-32767.32768.-368.550.dds");
    for(int j=0;j<64;j++)for(int i=0;i<160;i++)
        test(r.pixel[j*160+i]==32767+3*(i-64)+7*(95-j)-400);
    auto reject=[](const VirtualTerrain& bad){
        try{raster(bad);}catch(const std::invalid_argument&){return;}
        throw std::runtime_error("accepted invalid heightmap");
    };
    auto b=a;b.pages.pop_back();reject(b);
    b=a;b.pages.push_back(b.pages.front());reject(b);
    b=a;b.pages.front().samples[0].height=0;reject(b);
    b.pages.front().samples[0].height=32769;reject(b);
    for(auto& p:b.pages)for(auto& x:p.samples)x.height=32768;
    reject(b);reject({});
    std::cout<<"Self-test OK, 10240 vertices and six rejected inputs\n";return a;
}
int main(int argc,char** argv) try {
    if(argc!=5)throw std::invalid_argument("height world.svt|synthetic EDID terrain|custom NEW_FOLDER");
    bool custom=std::string(argv[3])=="custom";
    if(!custom && std::string(argv[3])!="terrain")throw std::invalid_argument("mode");
    auto vt=std::string(argv[1])=="synthetic"?synthetic():LoadVirtualTerrain(argv[1]);
    // The label is supplied by the tester. A real exporter must use the matching winning WRLD EDID.
    save(raster(vt),argv[4],argv[2],custom);
    return 0;
} catch(const std::exception& e){std::cerr<<e.what()<<"\n";return 1;}
