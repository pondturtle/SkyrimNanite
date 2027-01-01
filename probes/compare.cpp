// Compare exported conventional raster to independently dumped LAND, raw 256-unit grid and optional historical DDS.
#include "world/TerrainShadow.h"
#include "world/VirtualTerrain.h"
#include <iostream>
#include <fstream>
#include <map>
#include <set>
#include <vector>
#include <cmath>
#include <array>
#include <algorithm>
#include <filesystem>
namespace fs=std::filesystem;
using namespace snan::world;
using U=unsigned;
void check(bool x){if(!x)throw std::runtime_error("check failed");}
struct Metric{
    uint64_t n{},sum{},sqr{},pos{},neg{};
    std::map<int,uint64_t> hist;
    void add(int v){sum+=std::abs(v);sqr+=int64_t(v)*v;hist[std::abs(v)]++;pos+=v>0;neg+=v<0;n++;}
    int quant(double q){uint64_t t=0;for(auto [k,count]:hist)if((t+=count)>=q*n)return k;return -1;}
    void print(const char* label){std::cout<<label<<" n="<<n<<" zero="<<hist[0]<<" positive="<<pos<<" negative="<<neg<<" MAE="<<double(sum)/n<<" RMSE="<<sqrt(double(sqr)/n)<<" p95="<<quant(.95)<<" p99="<<quant(.99)<<" max="<<hist.rbegin()->first<<"\n";}
};
std::vector<uint16_t> read(const fs::path& path,int w,int h){
    std::ifstream f(path,std::ios::binary);
    uint32_t hd[32];f.read((char*)hd,128);
    check(f.good()&&hd[0]==0x20534444 && hd[3]==h && hd[4]==w &&hd[19]==32&&hd[20]==0x20000&&hd[22]==16&&hd[23]==65535);
    std::vector<uint16_t> data(size_t(w)*h);f.read((char*)data.data(),data.size()*2);
    check(f.good()&&f.peek()==EOF);return data;
}
int wmain(int argc,wchar_t**argv)try{
    if(argc!=4&&argc!=5)throw std::runtime_error("compare scanDir terrain.dds custom.dds [old_aligned.dds]");
    fs::path dir=argv[1];
    auto vt=LoadVirtualTerrain(dir/"world.svt");
    auto h=LoadTerrain(dir/"terrain.sthf",vt.world,vt.order);
    U width=(h.width-1)*2,height=(h.height-1)*2;
    auto d=read(argv[2],width,height);check(d==read(argv[3],width,height));
    std::vector<uint16_t> past;if(argc==5)past=read(argv[4],width,height);
    std::ifstream cells(dir/"land.bin",std::ios::binary);
    std::set<std::pair<int,int>>seen;
    std::vector<int> full(d.size()),interp(d.size());
    Metric nc,all,old,even,shadow,odd;
    auto sample=[&](U x,U y){auto c=h.samples.at(size_t(y)*h.width+x);check(c!=0);return (int(c)-32768)*2;};
    while(cells.peek()!=EOF){
        int x,y;std::array<uint16_t,1089> tile;
        cells.read((char*)&x,4);cells.read((char*)&y,4);cells.read((char*)tile.data(),tile.size()*2);
        check(cells.good()&&seen.emplace(x,y).second);
        for(U j=0;j<32;j++)for(U i=0;i<32;i++){
            int wx=x*4096+128*i,wy=y*4096+128*j;
            U col=(wx-h.originX)/128,row=(wy-h.originY)/128;
            check(col<width&&row<height);
            // Mirror CS scale + offset independently.
            auto dx=std::floor((wx-h.originX)/(width*128.)*width+.5);
            auto dy=std::floor((1-(wy-h.originY)/(height*128.))*height-.5);
            check(dx==col&&dy==height-1-row);
            size_t k=size_t(dy)*width+U(dx);
            int z=(int(tile[33*j+i])-32768)*2;
            check((int(d[k])-32767)*8==z);
            U left=col/2,right=(col+1)/2,bottom=row/2,top=(row+1)/2;
            int up=(sample(left,bottom)+sample(left,top)+sample(right,bottom)+sample(right,top))/4;
            if((i|j)&1)odd.add(up-z);else even.add(up-z);
            interp[k]=up;full[k]=z;all.add(up-z);
            if(!past.empty())old.add((int(past[k])-int(d[k]))*8);
        }
    }
    check(seen.size()*1024==d.size());check(even.hist[0]==even.n);
    even.print("common lattice");odd.print("interpolated");all.print("bilinear minus LAND");
    if(!past.empty())old.print("archived minus LAND");
    // Pure geometric control: west to east, 16 units down per 128-unit sample.
    for(U j=0;j<height;j++){
        int a=-100000,b=-100000;
        for(U i=0;i<width;i++){
            auto k=size_t(j)*width+i;
            a=std::max(a-16,full[k]);b=std::max(b-16,interp[k]);
            shadow.add(b-a);
        }
    }
    shadow.print("7.125 degree envelope minus full");
}catch(const std::exception&e){std::cerr<<e.what()<<'\n';return 1;}
