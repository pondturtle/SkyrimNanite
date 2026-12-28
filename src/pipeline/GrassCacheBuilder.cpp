#include "pipeline/GrassCacheBuilder.h"
#include "core/NifLoader.h"
#include "core/Quantization.h"
#include "world/CgidGrassLoader.h"
#include "pipeline/DistantTextureAtlas.h"
#include "pipeline/BinaryFile.h"
#include "core/Parallel.h"
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <format>
#include <iostream>
#include <map>
#include <numbers>
#include <set>
#include <stdexcept>
#include <tuple>
#include <xxhash.h>

namespace snan::pipeline
{
namespace fs = std::filesystem;
namespace
{
std::string assetPath(std::string_view path, std::string_view prefix)
{
    auto p = world::NormalizeVirtualPath(path);
    if (!p.empty() && !p.starts_with(prefix)) p.insert(0, prefix);
    return p;
}

std::string seasonOf(const fs::path &file)
{
    auto season = world::NormalizeVirtualPath(file.stem().extension().string());
    if (season.starts_with('.')) season.erase(0, 1);
    return season == "fal" ? "aut" : season;
}

std::vector<fs::path> cellFiles(const fs::path &dir, std::string_view worldspace,
                                const world::VirtualFileSystem &vfs, uint32_t limit, std::string_view chosen)
{
    const auto wanted = world::NormalizeVirtualPath(worldspace);
    std::map<std::pair<int32_t, int32_t>, fs::path> cells;
    auto add = [&](const fs::path &p) {
        std::string name;
        int32_t x, y;
        if (!world::ParseCgidFilename(p, name, x, y) || world::NormalizeVirtualPath(name) != wanted) return;
        auto [it, added] = cells.try_emplace({x, y}, p);
        // SGRS has one entry per coordinate. Prefer the chosen season, then the
        // unseasoned file, then green months. Alphabetical order would pick autumn.
        auto order = [&](const fs::path &v) {
            const auto season = seasonOf(v);
            const int rank = !chosen.empty() && season == chosen ? 0 : season.empty() ? 1 :
                             season == "sum" ? 2 : season == "spr" ? 3 : season == "aut" ? 4 : 5;
            return std::pair{rank, v.filename()};
        };
        if (!added && order(p) < order(it->second)) it->second = p;
    };
    if (dir.empty())
    {
        for (const auto &[key, p] : vfs.IndexedLoose())
            if (key.starts_with("grass\\") && key.find('\\', 6) == key.npos) add(p);
    }
    else
        for (const auto &e : fs::directory_iterator(dir))
            if (e.is_regular_file()) add(e.path());
    std::vector<fs::path> files;
    for (auto &[xy, p] : cells)
    {
        if (limit && files.size() == limit) break;
        files.push_back(std::move(p));
    }
    return files;
}

// Rank models by the unthinned population, but retain only the packed tufts
// needed for the final pass. Mesh IDs depend on global rank and material count.
struct PendingCell
{
    struct Shape
    {
        std::string path;
        size_t rawCount, end;
    };
    int32_t x{}, y{};
    std::vector<Shape> shapes;
    std::vector<SgrsGrassInstance> tufts;
};

void readCell(const fs::path &p, const GrassCookOptions &opts, PendingCell &out)
{
    world::VisitCgidSamples(p, opts.thinningStride, out.x, out.y,
        [&](const std::string &name, size_t raw, std::span<const world::CgidGrassSample> kept) {
            const auto first = out.tufts.size();
            out.tufts.resize(first + kept.size());
            auto at = first;
            for (const auto &v : kept)
            {
                // CGID stores the first row (cos, -sin) of a mesh-to-world rotation.
                const float yaw = std::atan2(-v.yawY, v.yawX);
                const float scale = std::clamp(1.f + v.scaleVariation, .35f, 2.2f) * opts.scaleBoost;
                auto &tuft = out.tufts[at++];
                std::ranges::copy(v.pos, tuft.pos);
                tuft.packed = PackGrassInstanceMeta(0, yaw, scale, v.brightness);
            }
            out.shapes.push_back({assetPath(name, "meshes\\"), raw, out.tufts.size()});
        });
}

uint32_t offset(size_t n)
{
    if (n > UINT32_MAX) throw std::length_error("Grass cache exceeds SGRS offset range");
    return static_cast<uint32_t>(n);
}

struct Bounds
{
    std::array<float, 3> lo{FLT_MAX, FLT_MAX, FLT_MAX}, hi{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    void include(int axis, float a, float b)
    {
        lo[axis] = std::min(lo[axis], a);
        hi[axis] = std::max(hi[axis], b);
    }
};

// Community Shaders' grass vertex stage, evaluated once in model space: the height
// within the clump, and a normal that treats the whole clump as a dome.
void shadeGrassVertices(const RawSubmeshInput &sub, std::span<SgrsGrassVertex> out)
{
    Bounds b;
    for (const auto &v : sub.vertices)
        for (int axis = 0; axis < 3; ++axis) b.include(axis, v.position[axis], v.position[axis]);
    const std::array center{(b.lo[0] + b.hi[0]) * .5f, (b.lo[1] + b.hi[1]) * .5f, (b.lo[2] + b.hi[2]) * .5f};
    float radius = 0;
    for (const auto &v : sub.vertices)
        radius = std::max(radius, std::hypot(v.position[0] - center[0], v.position[1] - center[1], v.position[2] - center[2]));
    // A negative height marks a fallback without canopy occlusion.
    const float height = center[2] > 1.f ? 2.f * center[2] : -std::max(center[2] + radius, 1.f);
    for (size_t i = 0; i < out.size(); ++i)
    {
        const auto &v = sub.vertices[i];
        const float exposure = height < 0 ? 1.f : std::clamp(v.position[2] / std::max(height, 1.f), 0.f, 1.f);
        out[i].color = (v.color & 0xffffffu) | uint32_t(std::lround(exposure * 255.f)) << 24;
        out[i].normal = EncodeOctahedralSnorm16(v.normal[0], v.normal[1], v.normal[2]);
        out[i].clump = EncodeOctahedralSnorm16(v.position[0], v.position[1],
                                               v.position[2] + .5f * std::max(std::abs(height), 1.f));
    }
}
using YawBounds = std::array<Bounds, 256>;

YawBounds rotatedBounds(std::span<const SgrsGrassVertex> vertices)
{
    YawBounds bounds;
    for (size_t yaw = 0; yaw < bounds.size(); ++yaw)
    {
        const float angle = float(yaw) * (2.f * std::numbers::pi_v<float> / 255.f);
        const float c = std::cos(angle), s = std::sin(angle);
        for (const auto &v : vertices)
        {
            float x = c * v.pos[0] - s * v.pos[1], y = s * v.pos[0] + c * v.pos[1];
            bounds[yaw].include(0, x, x);
            bounds[yaw].include(1, y, y);
            bounds[yaw].include(2, v.pos[2], v.pos[2]);
        }
    }
    return bounds;
}
}

std::vector<std::string> FullHeightGrassTextures(const SgrsGrassCache &grass,
                                                std::span<const std::string> objectTextures)
{
    std::set<std::string> candidates, excluded;
    for (const auto &path : objectTextures) excluded.insert(assetPath(path, "textures\\"));
    for (const auto &mesh : grass.meshes)
    {
        const auto path = assetPath(mesh.diffusePath, "textures\\");
        if (path.empty() || excluded.contains(path)) continue;
        if (uint64_t(mesh.vertexOffset) + mesh.vertexCount > grass.vertices.size())
            throw std::invalid_argument("Invalid grass vertex range");
        float lo = 1.f, hi = 0.f;
        for (const auto &vert : std::span(grass.vertices).subspan(mesh.vertexOffset, mesh.vertexCount))
        {
            const float v = UnpackHalf2(vert.uvHalf)[1];
            if (!std::isfinite(v)) { excluded.insert(path); break; }
            lo = std::min(lo, v);
            hi = std::max(hi, v);
        }
        // Allow small UV overscan but leave deliberately half-mapped or tiled atlases alone.
        if (lo >= -.05f && lo <= .2f && hi >= .8f && hi <= 1.05f) candidates.insert(path);
        else excluded.insert(path);
    }
    for (const auto &path : excluded) candidates.erase(path);
    return {candidates.begin(), candidates.end()};
}

std::vector<std::string> GrassOnlyTextures(const SgrsGrassCache &grass, std::span<const std::string> objectTextures)
{
    std::set<std::string> paths;
    for (const auto &mesh : grass.meshes)
        if (const auto path = assetPath(mesh.diffusePath, "textures\\"); !path.empty()) paths.insert(path);
    for (const auto &path : objectTextures) paths.erase(assetPath(path, "textures\\"));
    return {paths.begin(), paths.end()};
}

void BuildDistantGrassCache(const fs::path &grassDir, std::string_view worldspaceName,
                            const world::VirtualFileSystem &vfs, const GrassCookOptions &opts,
                            SgrsGrassCache &outCache, GrassCookStats &outStats)
{
    if (opts.thinningStride < 1 || opts.thinningStride > 16 || !std::isfinite(opts.scaleBoost) || opts.scaleBoost <= 0)
        throw std::invalid_argument("Grass stride must be 1..16 and scale boost must be finite and positive");

    const auto files = cellFiles(grassDir, worldspaceName, vfs, opts.maxCells, opts.season);
    SgrsGrassCache cache;
    GrassCookStats stats;
    std::map<std::string, uint64_t> frequencies;
    std::vector<PendingCell> cells(files.size());
    std::vector<std::string> errors(files.size());
    ParallelFor(files.size(), opts.threads, [&](size_t i) {
        try { readCell(files[i], opts, cells[i]); }
        catch (const world::CgidFormatError &e) {
            if (!opts.skipMalformedCells) throw;
            errors[i] = e.what();
        }
    });
    // The streaming visitor may already have delivered some shapes before
    // finding corruption. Drop the entire cell, retaining its source below
    // so a corrected file invalidates the build.
    size_t good = 0;
    for (size_t i = 0; i < files.size(); ++i) {
        if (!errors[i].empty()) {
            stats.skippedCells.push_back(std::move(errors[i]));
            continue;
        }
        ++stats.seasons[seasonOf(files[i])];
        if (good != i) cells[good] = std::move(cells[i]);
        ++good;
    }
    cells.resize(good);
    for (const auto &cell : cells)
    {
        for (const auto &shape : cell.shapes)
        {
            stats.rawInstances += shape.rawCount;
            frequencies[shape.path] += shape.rawCount;
        }
    }
    std::vector<std::pair<std::string, uint64_t>> ranked(frequencies.begin(), frequencies.end());
    std::ranges::sort(ranked, [](const auto &a, const auto &b) {
        return a.second != b.second ? a.second > b.second : a.first < b.first;
    });
    stats.referencedNifs = ranked.size();
    for (const auto& pair : ranked) stats.sources.push_back(pair.first);
    if (grassDir.empty())
        for (const auto& file : files) stats.sources.push_back("grass\\" + file.filename().string());
    std::map<std::string, std::vector<uint8_t>> meshIds;
    std::set<std::string> textures;
    std::vector<YawBounds> bounds;
    struct Model
    {
        std::vector<RawSubmeshInput> subs;
        std::string error;
        bool unread{};
    };
    std::vector<Model> models(ranked.size());
    ParallelFor(ranked.size(), opts.threads, [&](size_t i) {
        const auto &path = ranked[i].first;
        auto &[subs, error, unread] = models[i];
        std::vector<uint8_t> bytes;
        if (!vfs.ReadFile(path, bytes))
        {
            error = path + ": missing grass NIF";
            unread = vfs.Exists(path);
        }
        else if (!LoadNifFromMemory(bytes, path, {.skipSkinned = false, .grass = true}, subs, &error) && error.empty())
            error = path + ": failed to load grass NIF";
    });
    for (size_t rank = 0; rank < ranked.size(); ++rank)
    {
        const auto &path = ranked[rank].first;
        auto &[subs, error, unread] = models[rank];
        stats.unread |= unread;
        if (!error.empty())
        {
            stats.skippedMeshes.push_back(error);
            continue;
        }

        // A GPU mesh has one texture and threshold. Combine compatible submeshes,
        // and emit one draw instance per material for tufts that use several.
        using Material = std::tuple<std::string, float, bool>;
        std::map<Material, std::vector<const RawSubmeshInput *>> groups;
        for (auto &sub : subs)
            groups[{assetPath(sub.material.diffusePath, "textures\\"), sub.material.alphaThreshold, sub.sphereNormals}].push_back(&sub);
        if (cache.meshes.size() + groups.size() > kMaxSgrsMeshes)
        {
            ++stats.cappedNifs;
            continue;
        }
        ++stats.cookedNifs;
        for (const auto &[material, group] : groups)
        {
            meshIds[path].push_back(static_cast<uint8_t>(cache.meshes.size()));
            auto &m = cache.meshes.emplace_back();
            m.nifPath = path;
            m.diffusePath = std::get<0>(material);
            m.alphaThreshold = std::get<1>(material);
            m.flags = std::get<2>(material) ? kSgrsMeshSphereNormals : 0u;
            m.boundingRadius = 0.f;
            m.vertexOffset = offset(cache.vertices.size());
            m.indexOffset = offset(cache.indices.size());
            for (auto sub : group)
            {
                const auto base = offset(cache.vertices.size()) - m.vertexOffset;
                for (auto &v : sub->vertices)
                {
                    auto &out = cache.vertices.emplace_back();
                    std::ranges::copy(v.position, out.pos);
                    out.uvHalf = PackHalf2(v.uv[0], v.uv[1]);
                    m.boundingRadius = std::max(m.boundingRadius, std::hypot(out.pos[0], out.pos[1], out.pos[2]));
                }
                shadeGrassVertices(*sub, std::span(cache.vertices).last(sub->vertices.size()));
                for (auto i : sub->indices) cache.indices.push_back(base + i);
            }
            m.vertexCount = offset(cache.vertices.size()) - m.vertexOffset;
            m.indexCount = offset(cache.indices.size()) - m.indexOffset;
            if (!m.diffusePath.empty()) textures.insert(m.diffusePath);
        }
    }

    models.clear();
    bounds.resize(cache.meshes.size());
    ParallelFor(cache.meshes.size(), opts.threads, [&](size_t i) {
        const auto &m = cache.meshes[i];
        bounds[i] = rotatedBounds(std::span(cache.vertices).subspan(m.vertexOffset, m.vertexCount));
    });

    std::vector<std::string> sheets;
    for (const auto &m : cache.meshes) sheets.push_back(m.diffusePath);
    const auto complex = FindComplexGrass(vfs, sheets, &stats.unread);
    for (size_t i = 0; i < complex.size(); ++i)
        if (complex[i]) cache.meshes[i].flags |= kSgrsMeshComplex;

    size_t instanceCount = 0;
    for (const auto &cell : cells)
    {
        auto &record = cache.cells.emplace_back();
        record.cellX = cell.x;
        record.cellY = cell.y;
        record.instanceOffset = offset(instanceCount);
        size_t begin = 0;
        for (const auto &shape : cell.shapes)
        {
            if (auto ids = meshIds.find(shape.path); ids != meshIds.end())
            {
                instanceCount += (shape.end - begin) * ids->second.size();
                stats.retainedTufts += shape.end - begin;
            }
            begin = shape.end;
        }
        record.instanceCount = offset(instanceCount) - record.instanceOffset;
    }
    cache.instances.resize(instanceCount);
    ParallelFor(cells.size(), opts.threads, [&](size_t i) {
        auto &cell = cells[i];
        auto &record = cache.cells[i];
        auto *next = cache.instances.data() + record.instanceOffset;
        Bounds cellBounds;
        size_t begin = 0;
        for (const auto &shape : cell.shapes)
        {
            const auto ids = meshIds.find(shape.path);
            const auto tufts = std::span(cell.tufts).subspan(begin, shape.end - begin);
            begin = shape.end;
            if (ids == meshIds.end()) continue;
            for (const auto &v : tufts)
            {
                for (auto id : ids->second)
                {
                    auto &instance = *next++;
                    instance = v;
                    instance.packed |= id;
                    const auto &extent = bounds[id][(instance.packed >> 8) & 255];
                    const float drawnScale = .25f + float((instance.packed >> 16) & 255) * (2.f / 255.f);
                    for (int axis = 0; axis < 3; ++axis)
                        cellBounds.include(axis, v.pos[axis] + drawnScale * extent.lo[axis],
                                                 v.pos[axis] + drawnScale * extent.hi[axis]);
                }
            }
        }
        cell = {};
        if (record.instanceCount)
        {
            std::ranges::copy(cellBounds.lo, record.aabbMin);
            std::ranges::copy(cellBounds.hi, record.aabbMax);
        }
    });
    stats.diffusePaths.assign(textures.begin(), textures.end());
    outCache = std::move(cache);
    outStats = std::move(stats);
}

namespace
{
constexpr uint32_t grassIndexMagic = 0x58495247; // GRIX
constexpr uint32_t grassRecipe = 2;              // Raise when the same input would give another cache.
constexpr size_t grassIndexLimit = 64u << 20;

class IndexWriter
{
  public:
    std::string bytes;
    void number(uint64_t v) { bytes.append(reinterpret_cast<const char *>(&v), sizeof(v)); }
    void string(std::string_view s) { number(s.size()); bytes.append(s); }
    void strings(const std::vector<std::string> &list)
    {
        number(list.size());
        for (const auto &s : list) string(s);
    }
};
class IndexReader
{
  public:
    std::string_view bytes;
    uint64_t number()
    {
        uint64_t v;
        if (bytes.size() < sizeof(v)) throw std::runtime_error("Truncated grass index");
        std::memcpy(&v, bytes.data(), sizeof(v));
        bytes.remove_prefix(sizeof(v));
        return v;
    }
    std::string string()
    {
        const auto n = number();
        if (n > bytes.size()) throw std::runtime_error("Truncated grass index");
        std::string s(bytes.substr(0, size_t(n)));
        bytes.remove_prefix(size_t(n));
        return s;
    }
    std::vector<std::string> strings()
    {
        const auto n = number();
        if (n > bytes.size() / sizeof(uint64_t)) throw std::runtime_error("Truncated grass index");
        std::vector<std::string> list(static_cast<size_t>(n));
        for (auto &s : list) s = string();
        return list;
    }
};
std::string grassSettings(std::string_view worldspace, const GrassCookOptions &opts)
{
    return std::format("{}|{}|{}|{}|{}|{}", grassRecipe, world::NormalizeVirtualPath(worldspace), opts.thinningStride,
                       std::bit_cast<uint32_t>(opts.scaleBoost), opts.maxCells, opts.season);
}
uint64_t fileDigest(const fs::path &file)
{
    const io::MappedFile map(file);
    return XXH64(map.bytes().data(), map.bytes().size(), 0);
}
// Every model, cell and sheet. A missing model counts as well, since adding it changes the result.
std::vector<std::string> grassInputs(const SgrsGrassCache &cache, const GrassCookStats &stats)
{
    auto inputs = stats.sources;
    const std::set<std::string> sheets = [&] {
        std::set<std::string> s;
        for (const auto &m : cache.meshes) if (!m.diffusePath.empty()) s.insert(m.diffusePath);
        return s;
    }();
    inputs.insert(inputs.end(), sheets.begin(), sheets.end());
    return inputs;
}
// False if a file is there but has no identity.
bool identify(const world::VirtualFileSystem &vfs, const std::vector<std::string> &inputs, unsigned threads,
              std::vector<world::SourceIdentity> &out)
{
    out.assign(inputs.size(), {});
    std::atomic_bool good = true;
    ParallelFor(inputs.size(), threads, [&](size_t i) {
        if (good && !vfs.Identify(inputs[i], out[i]) && vfs.Exists(inputs[i])) good = false;
    });
    return good;
}
}

void SaveGrassIndex(const fs::path &folder, std::string_view worldspaceName, const world::VirtualFileSystem &vfs,
                    const GrassCookOptions &opts, const SgrsGrassCache &cache, const GrassCookStats &stats, uint64_t started)
{
    if (stats.unread || !stats.skippedCells.empty()) return;
    const auto inputs = grassInputs(cache, stats);
    std::vector<world::SourceIdentity> found;
    if (!identify(vfs, inputs, opts.threads, found)) return;
    // Files written in the same clock tick can share a change time.
    if (std::ranges::any_of(found, [&](const auto &id) { return id.changed && id.changed + 2'500'000 >= started; })) return;
    IndexWriter w;
    w.string(grassSettings(worldspaceName, opts));
    w.number(fileDigest(folder / "grass.sgrs"));
    w.strings(inputs);
    for (const auto &id : found) w.bytes.append(reinterpret_cast<const char *>(&id), sizeof(id));
    for (const uint64_t n : {stats.rawInstances, stats.retainedTufts, uint64_t(stats.referencedNifs), uint64_t(stats.cookedNifs),
                             uint64_t(stats.cappedNifs)}) w.number(n);
    w.strings(stats.diffusePaths);
    w.strings(stats.skippedMeshes);
    w.strings(stats.sources);
    w.number(stats.seasons.size());
    for (const auto &[season, count] : stats.seasons) { w.string(season); w.number(count); }
    io::Writer file(folder / "grass.sidx");
    file.number(grassIndexMagic);
    file.number(1u);
    file.number(uint64_t(XXH64(w.bytes.data(), w.bytes.size(), 0)));
    file.bytes(w.bytes.data(), w.bytes.size());
    file.finish();
}

bool ReuseGrassCache(const fs::path &previous, const fs::path &folder, std::string_view worldspaceName,
                     const world::VirtualFileSystem &vfs, const GrassCookOptions &opts, bool link,
                     SgrsGrassCache &outCache, GrassCookStats &outStats, bool withInstances)
try
{
    const auto index = previous / "grass.sidx", old = previous / "grass.sgrs";
    if (!fs::exists(index) || !fs::exists(old)) return false;
    io::Reader reader(index);
    reader.header(grassIndexMagic);
    const auto checksum = reader.number<uint64_t>();
    if (reader.remaining > grassIndexLimit) return false;
    std::string bytes(size_t(reader.remaining), 0);
    reader.bytes(bytes.data(), bytes.size());
    if (XXH64(bytes.data(), bytes.size(), 0) != checksum) return false;
    IndexReader r{bytes};
    if (r.string() != grassSettings(worldspaceName, opts)) return false;
    const auto digest = r.number();
    const auto inputs = r.strings();
    std::vector<world::SourceIdentity> expected(inputs.size()), found;
    const auto size = expected.size() * sizeof(world::SourceIdentity);
    if (size > r.bytes.size()) return false;
    std::memcpy(expected.data(), r.bytes.data(), size);
    r.bytes.remove_prefix(size);
    GrassCookStats stats;
    stats.rawInstances = r.number();
    stats.retainedTufts = r.number();
    stats.referencedNifs = size_t(r.number());
    stats.cookedNifs = size_t(r.number());
    stats.cappedNifs = size_t(r.number());
    stats.diffusePaths = r.strings();
    stats.skippedMeshes = r.strings();
    stats.sources = r.strings();
    for (auto n = r.number(); n; --n) { auto season = r.string(); stats.seasons[season] = size_t(r.number()); }
    if (!r.bytes.empty()) return false;

    // The same cells in the same order, then the same file behind every name.
    std::vector<std::string> cells;
    for (const auto &file : cellFiles({}, worldspaceName, vfs, opts.maxCells, opts.season))
        cells.push_back("grass\\" + file.filename().string());
    const auto kept = stats.sources.size() - std::min(stats.sources.size(), stats.referencedNifs);
    if (!std::ranges::equal(cells, std::span(stats.sources).last(kept)) ||
        !identify(vfs, inputs, opts.threads, found) || found != expected) return false;

    io::PendingFile grass(folder / "grass.sgrs"), record(folder / "grass.sidx");
    for (auto *file : {&grass, &record})
    {
        const auto from = file == &grass ? old : index;
        if (!link || !CreateHardLinkW(file->temporary.c_str(), from.c_str(), nullptr)) fs::copy_file(from, file->temporary);
    }
    // Check the staged bytes before trusting the instance count for an allocation.
    if (fileDigest(grass.temporary) != digest) return false;
    SgrsGrassCache cache;
    if (!LoadSgrsFile(grass.temporary, cache, nullptr, withInstances) || grassInputs(cache, stats) != inputs) return false;
    grass.publish();
    record.publish();
    outCache = std::move(cache);
    outStats = std::move(stats);
    return true;
}
catch (const std::exception &e)
{
    std::clog << std::format("Rebuilding grass: {}\n", e.what());
    return false;
}
}
