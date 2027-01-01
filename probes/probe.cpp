// Offline synthetic test. fixtures.py extracts the original and patched groundNoise
// sections verbatim from snan_cook_world.cpp into the two .inl files below.
#include "pipeline/BinaryFile.h"
#include "pipeline/DistantTextureAtlas.h"
#include "pipeline/ProfileSources.h"
#include "pipeline/GroundNoise.h"
#include "world/EsmWorldScanner.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <format>
#include <fstream>
#include <iostream>
#include <sstream>
#include <unordered_set>
using namespace snan;
using namespace snan::pipeline;
namespace fs = std::filesystem;
static void check(bool valid, const char* message) {
    if (!valid) throw std::runtime_error(message);
}
static void solid(const fs::path& path, unsigned value) {
    fs::create_directories(path.parent_path());
    uint32_t h[32]{0x20534444,124,0x100f,64,64,256};
    h[19]=32; h[20]=0x41; h[22]=32; h[23]=255; h[24]=0xff00;
    h[25]=0xff0000; h[26]=0xff000000; h[27]=0x1000;
    std::array<uint32_t,4096> pixels;
    pixels.fill(0xff000000 | value*0x010101);
    std::ofstream file(path,std::ios::binary);
    file.exceptions(std::ios::badbit | std::ios::failbit);
    file.write(reinterpret_cast<const char*>(h),sizeof h);
    file.write(reinterpret_cast<const char*>(pixels.data()),sizeof pixels);
}
static std::string tile(int i) {
    return std::format("textures\\terrain\\tamriel\\tamriel.4.{}.0.dds",i*4);
}
struct Result { ProfileSources saved; bool normalized; std::string trace; };
static Result run(const fs::path& data, const fs::path& out, bool fixed, int n, bool alternate=false) {
    check(fs::create_directory(out),"scratch folder already exists");
    const bool groundNoise=true, onlyDarkNoise=true;
    struct { std::string worldspaceEditorId="Tamriel"; } world;
    struct { unsigned threads=1; } opts;
    world::VirtualFileSystem meshes, fallback;
    meshes.MountIndexedLooseRoots(std::array{data},std::array<std::string_view,1>{"textures"});
    world::GroundAlbedoSample groundSample;
    groundSample.diffusePaths={"textures\\landscape\\soil.dds","textures\\landscape\\other.dds"};
    for (int i=0;i<n;++i)
        groundSample.blocks.push_back({i*4,0,1,{{unsigned(alternate && i==n-1),1,1,1,1}}});
    std::ostringstream side;
    std::vector<std::string> sourcePaths;
    if (fixed) {
#include "fixed.inl"
    } else {
#include "base.inl"
    }
    ProfileSources sources;
    sources.world=0x3c;
    sources.full={"fixture.esp"};
    sources.plugins={IdentifyProfileFile("fixture.esp",data/"fixture.esp")};
    CaptureProfileAssets(sources,meshes,sourcePaths);
    std::ofstream(out/"world.swld") << "synthetic stub for manifest binding";
    std::ofstream(out/"world.sman") << "synthetic stub for manifest binding";
    SaveProfileSources(out/"world.ssrc",sources);
    auto saved=LoadProfileSources(out/"world.ssrc");
    check(saved.assets==sources.assets,"profile round trip");
    check(FirstChangedSource(saved,data).empty(),"fresh source rejected");
    return {std::move(saved),fs::exists(out/"noise.dds"),side.str()};
}
static void test(const fs::path& root, bool fixed) {
    const auto data=root/"Data";
    check(fs::create_directories(data),"fixture must be fresh");
    std::ofstream(data/"fixture.esp")<<"placeholder for identity only";
    solid(data/"textures/terrain/noise.dds",132);
    solid(data/"textures/landscape/soil.dds",51);
    for (int i=0;i<9;++i) solid(data/tile(i),i>=4 && i<8 ? 64 : 51);
    auto first=run(data,root/"A",fixed,9);
    const auto changed = [&](const ProfileSources& s, const std::string& path, bool expected) {
        const auto msg=FirstChangedSource(s,data);
        std::cout << path << " -> " << (msg.empty()?"current":msg) << '\n';
        check(expected?msg.contains(path):msg.empty(),"unexpected cache verdict");
    };
    const auto rewrite=[&](int i, int gray) {
        auto p=data/tile(i);
        auto old=fs::last_write_time(p);
        solid(p,gray);
        fs::last_write_time(p,old+std::chrono::seconds(4));
    };
    std::cout<<(fixed?"PATCHED":"ORIGINAL")<<" first bake: "<<first.saved.assets.size()<<" unique inputs\n"<<first.trace;
    check(first.normalized && first.trace.contains("1.00x") && first.trace.contains("(9 blocks)"),"initial result");
    solid(data/"textures/terrain/tamriel/unrelated.dds",51);
    changed(first.saved,"unrelated.dds",false);
    rewrite(8,64);
    changed(first.saved,tile(8),fixed);
    auto second=run(data,root/"B",fixed,9);
    std::cout<<"after tile 9: "<<second.trace;
    check(!second.normalized && second.trace.contains("1.25x") && second.trace.contains("(9 blocks)"),"changed result");
    rewrite(1,64);
    changed(second.saved,tile(1),true);
    for(int i=9;i<16;++i) solid(data/tile(i),51);
    auto full=run(data,root/"C",fixed,16);
    check(full.trace.contains("(16 blocks)"),"full sample");
    unsigned tiles=0;
    for(const auto& item:full.saved.assets) tiles+=item.path.contains("tamriel.4.");
    std::cout<<"measured 16, tracked "<<tiles<<'\n';
    check(tiles==(fixed?16u:8u),"coverage");
    rewrite(15,64);
    changed(full.saved,tile(15),fixed);
    auto missing=run(data,root/"D",fixed,16,true);
    check(missing.trace.contains("(15 blocks)"),"missing diffuse");
    solid(data/"textures/landscape/other.dds",51);
    changed(missing.saved,"textures\\landscape\\other.dds",fixed);
}
int main() try {
    auto root=fs::current_path();
    test(root/"baseline",false);
    test(root/"patched",true);
    std::cout<<"PASS\n";
    return 0;
} catch(const std::exception& e) {std::cerr<<"FAIL "<<e.what()<<'\n';return 1;}
