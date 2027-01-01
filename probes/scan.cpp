#include "world/EsmWorldScanner.h"
#include "world/Mo2Profile.h"
#include "pipeline/VirtualTerrainMaterials.h"
#include <iostream>
#include <fstream>
#include <algorithm>
#include <set>
#include <filesystem>
#include <map>
using namespace snan;
using namespace snan::world;
using namespace snan::pipeline;
namespace fs=std::filesystem;
using U=uint32_t;
int wmain(int argc,wchar_t**argv) try {
 if(argc!=5)return 2;
 SetEnvironmentVariableW(L"SNAN_ATLAS_WARP",L"1");SetEnvironmentVariableW(L"SNAN_ADAPTER",nullptr);
 std::cout<<std::unitbuf;
 fs::path out(argv[4]);if(!fs::create_directory(out))return 3;
 VirtualFileSystem vfs;
 Mo2Options opts;opts.directory=argv[1];opts.profile=argv[2];opts.stockData=argv[3];opts.lenient=true;
 auto p=MountMo2Profile(vfs,opts);
 std::cout<<"profile plugins="<<p.plugins.size()<<" bsa="<<p.archiveCount<<" skipped="<<p.skipped.size()<<" modCount="<<p.modCount<<"\n";
 for(auto& skip:p.skipped)std::cerr<<"skip "<<skip<<'\n';
 std::ofstream pl(out/"order.txt");for(auto& path:p.plugins)pl<<path.filename().string()<<"\n";
 TerrainHeightfield ht;LandSurface land;
 WorldScanOptions o;o.landSurface=&land;o.terrain=&ht;o.landscapeTextures=true;o.landMaterials=true;o.lenient=true;o.swapFiles=p.swaps;
 auto world=WorldScan(p.plugins,0x3c,p.omittedRecords,o).Finish(o,nullptr,true);
 std::cout<<"Tamriel placements="<<world.instances.size()<<" LAND="<<land.tiles.size()<<" ltex="<<land.diffuse.size()<<" normals="<<land.materials->normal.size()<<" STHF "<<ht.width<<'x'<<ht.height<<" origin "<<ht.originX<<','<<ht.originY<<" holes="<<std::ranges::count(ht.samples,0)<<"\n";
 if(land.tiles.empty())return 4;
 SaveTerrain(out/"terrain.sthf",ht,world.worldspaceFormId,world.loadOrderHash);
 std::map<U,size_t> quads,amount;std::map<U,LandCoord> first;
 std::ofstream cells(out/"land.bin",std::ios::binary);
 for(const auto&[coord,tile]:land.tiles){
  for(int n:{coord.first,coord.second})cells.write((const char*)&n,4);
  for(auto& s:tile.samples)cells.write((const char*)&s.height,2);
  for(auto&q:tile.quads)for(int j=0;j<8;++j){
   size_t w=0;for(auto&b:q.weights)w+=b[j];
   auto id=q.layers[j];if(w){quads[id]++;amount[id]+=w;first.try_emplace(id,coord);}
  }
 }
 cells.close();
 if(land.materials->defaults){auto d=*land.materials->defaults; std::cout<<"WRLD "<<d.minimum.first<<','<<d.minimum.second<<" to "<<d.maximum.first<<','<<d.maximum.second<<" code="<<d.height<<"\n";}
 std::ofstream text(out/"bindings.tsv");
 for(auto [id,path]:land.diffuse){
  auto&ns=land.materials->normal;std::string normal=ns.count(id)?ns.at(id):"";
  text<<std::hex<<id<<std::dec<<'\t'<<path<<'\t'<<normal<<'\t'<<quads[id]<<'\t'<<amount[id]<<'\t'<<first[id].first<<'\t'<<first[id].second<<'\t'<<vfs.Exists(path)<<'\t'<<vfs.Exists(normal)<<'\n';
 }
 text.close();
 auto vt=BuildVirtualTerrain(land,world.worldspaceFormId,world.loadOrderHash);
 std::cout<<"Virtual pages="<<vt.pages.size()<<" clusters="<<vt.clusters.size()<<"\n";
 SaveVirtualTerrain(out/"world.svt",vt,3);
 if(LoadVirtualTerrain(out/"world.svt",vt.world,vt.order)!=vt)return 5;
#if LAB_DEFAULT
 // Controlled comparison only. Inputs verified independently from the winning TXST.
 const U substitute=0xFF000801;
 if (land.diffuse.contains(substitute))return 20;
 auto colorPath=std::string{"textures\\pbr\\landscape\\dirt02.dds"};
 auto normPath=std::string{"textures\\pbr\\landscape\\dirt02_n.dds"};
 if(!vfs.Exists(colorPath)||!vfs.Exists(normPath))return 21;
 size_t changed=0,explicitMissing=0,cellsChanged=0;
 std::ofstream detail(out/"default.tsv");
 for(auto& pg:vt.pages){
  auto& tile=land.tiles.at({pg.x,pg.y});
  auto& water=land.materials->water;
  auto it=water.find({pg.x,pg.y});bool wet=it!=water.end();
  bool any=false;
  for(int i=0;i<4;i++){
   auto& q=tile.quads[i];
   if(q.layers[0]){if(!land.diffuse.contains(q.layers[0]))++explicitMissing;continue;}
   unsigned sum=0,dry=0,dry50=0;
   int dz=-1000000;
   for(int v=0;v<17;v++)for(int u=0;u<17;u++){
    auto z=(int(pg.samples[((i>>1)*16+v)*33+16*(i&1)+u].height)-32768)*2;
    int residual=255;auto& w=q.weights[17*v+u];for(int c=1;c<8;c++)residual-=w[c];
    if(residual<=0)continue;
    sum+=residual;
    if(wet && z>it->second) {dry++;if(residual>=128)dry50++;dz=std::max(dz,int(z-it->second));}
   }
   detail<<pg.x<<'\t'<<pg.y<<'\t'<<i<<'\t'<<wet<<'\t'<<sum<<'\t'<<dry<<'\t'<<dry50<<'\t'<<dz<<'\n';
   q.layers[0]=substitute;any=true;++changed;
  }
  cellsChanged+=any;
 }
 std::cout<<"null="<<changed<<" cells="<<cellsChanged<<" unresolved="<<explicitMissing<<"\n";
 land.diffuse[substitute]=colorPath;
 land.materials->normal[substitute]=normPath;
#endif
 TerrainMaterialStats stats;std::vector<std::string> sources;
 auto mat=BakeTerrainMaterials(vfs,nullptr,land,vt,128,3,sources,stats);
 std::cout<<"diffuse="<<mat.diffuse.paths.size()<<" normal="<<mat.normal.paths.size()<<" missing="<<stats.missing<<" base="<<stats.bases<<" paint="<<stats.painted<<" normals="<<stats.normals<<" snow="<<stats.snow<<" water="<<stats.water<<" nativeEdges="<<mat.nativeEdges.size()<<"\n";
 std::ofstream dep(out/"dep.txt");for(auto&path:sources)dep<<path<<'\n';
 SaveTerrainMaterials(out,vt,mat);
 TerrainPaintUsage usage;auto loaded=LoadTerrainMaterials(out,vt,&usage);
 if(mat.pages!=loaded.pages||mat.nativeEdges!=loaded.nativeEdges)return 6;
 std::cout<<"passed reload paired="<<usage.pairedMaps<<" layers="<<usage.layers<<"\n";
 std::ofstream palette(out/"palettes.tsv");
 std::map<U,uint64_t> usageWeight;std::map<U,int> usageCount;size_t anyPbr=0,allPbr=0,bad=0,unpainted=0;
 std::ofstream rgb(out/"coarse.bin",std::ios::binary);
 for(size_t i=0;i<vt.pages.size();i++){
   auto&pge=vt.pages[i];auto c=LandCoord{pge.x,pge.y};
   auto& m=loaded.pages[i];rgb.write((const char*)m.color.data(),sizeof(m.color));
   if(!land.tiles.contains(c))continue;
   TerrainPaint paint;if(!m.Decode(paint))return 7;
   bool any=false,all=true;
   for(auto&q:paint.quads)for(unsigned j=0;j<8;j++){
    size_t w=0;for(auto&b:q.weights)w+=b[j];if(!w)continue;
    auto d=q.palette[j]&4095u;
    if(!d)bad++;if(!j&&!q.palette[j])unpainted++;
    usageWeight[q.palette[j]]+=w;usageCount[q.palette[j]]++;
    bool pbr=loaded.diffuse.paths[d].starts_with("textures\\pbr\\");
    any|=pbr;all&=pbr;
   }
   anyPbr+=any;allPbr+=all;
 }
 for(auto [id,w]:usageWeight)palette<<id<<'\t'<<loaded.diffuse.paths[id&4095u]<<'\t'<<loaded.normal.paths[(id>>12)&4095u]<<'\t'<<(id>>24)<<'\t'<<usageCount[id]<<'\t'<<w<<'\n';
 std::cout<<"authored pages anyPBR="<<anyPbr<<" allPBR="<<allPbr<<" bad="<<bad<<" unmappedBase="<<unpainted<<"\n";
} catch(const std::exception&e){std::cerr<<"failure "<<e.what()<<'\n';return 1;}
