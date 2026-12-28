#include "AutoCook.h"
#include "pipeline/ProfileSources.h"
#include "skse/Config.h"
#include "skse/SessionDiagnostics.h"
#include "world/EsmWorldScanner.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <KnownFolders.h>
#include <Psapi.h>
#include <ShlObj.h>
#include <SimpleIni.h>
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cctype>
#include <format>
#include <fstream>
#include <future>
#include <mutex>
#include <set>
#include <unordered_set>
#include <xxhash.h>

namespace snan::autocook {
namespace {
// Raise this when the cooker writes something a finished build does not have yet.
constexpr std::string_view kBuildFormat = "one-click-4"; // Recook grass with corrected CGID yaw.

std::string lower(std::string_view text) {
    std::string out(text);
    for (auto& c : out)
        if (c >= 'A' && c <= 'Z') c = char(c + 32);
    return out;
}
bool worldName(std::string_view name) {
    return !name.empty() && name.size() <= 255 && std::ranges::all_of(name, [](unsigned char c) {
        return std::isalnum(c) || c == '_';
    });
}
std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}
fs::path knownFolder(const GUID& id) {
    PWSTR raw{};
    fs::path result;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &raw))) result = raw;
    CoTaskMemFree(raw);
    return result;
}
template <class F> void eachLine(std::string_view text, F f) {
    if (text.starts_with("\xef\xbb\xbf")) text.remove_prefix(3);
    while (!text.empty()) {
        const auto end = text.find('\n');
        if (const auto line = trim(text.substr(0, end)); !line.empty()) f(line);
        if (end == text.npos) return;
        text.remove_prefix(end + 1);
    }
}
// One value, with a trailing comment removed. The last assignment does not win, the first does,
// like the game's own reader.
std::string_view value(std::string_view text, std::string_view section, std::string_view key) {
    std::string_view found;
    bool inside = false, done = false;
    eachLine(text, [&](std::string_view line) {
        if (done || line.front() == ';' || line.front() == '#') return;
        if (line.front() == '[') {
            inside = lower(trim(line.substr(1, line.find(']') - 1))) == lower(section);
            return;
        }
        const auto split = line.find('=');
        if (!inside || split == line.npos || lower(trim(line.substr(0, split))) != lower(key)) return;
        found = trim(line.substr(split + 1));
        found = trim(found.substr(0, found.find_first_of(";#")));
        done = true;
    });
    return found;
}
class Key {
    std::uint64_t hash_ = 0;

public:
    void Text(std::string_view text) {
        const auto size = std::uint64_t(text.size());
        hash_ = XXH64(&size, sizeof(size), hash_);
        hash_ = XXH64(text.data(), text.size(), hash_);
    }
    void Number(std::uint64_t n) { hash_ = XXH64(&n, sizeof(n), hash_); }
    std::uint64_t Value() const { return hash_; }
};
template <class F> void list(const fs::path& pattern, F f) {
    WIN32_FIND_DATAW data{};
    const auto h = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr,
                                    FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        f(std::wstring_view(data.cFileName), std::uint64_t(data.nFileSizeHigh) << 32 | data.nFileSizeLow,
          std::uint64_t(data.ftLastWriteTime.dwHighDateTime) << 32 | data.ftLastWriteTime.dwLowDateTime);
    } while (FindNextFileW(h, &data));
    FindClose(h);
}
bool isFile(const fs::path& path) {
    const auto a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
bool isFolder(const fs::path& path) {
    const auto a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
void writeText(const fs::path& file, std::string_view text) {
    fs::create_directories(file.parent_path());
    auto temporary = file;
    temporary += L".tmp";
    {
        std::ofstream out(temporary, std::ios::binary);
        out.write(text.data(), std::streamsize(text.size()));
        out.close();
        if (!out) throw std::runtime_error("Cannot write " + Utf8(file));
    }
    if (!MoveFileExW(temporary.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING))
        throw std::system_error(int(GetLastError()), std::system_category(), "Cannot write " + Utf8(file));
}
std::uint64_t number(std::string_view text, int base = 10) {
    std::uint64_t n{};
    std::from_chars(text.data(), text.data() + text.size(), n, base);
    return n;
}
std::string oneLine(std::string_view text) {
    std::string out(text.substr(0, 400));
    for (auto& c : out)
        if (c == '\n' || c == '\r' || c == ';' || c == '#') c = ' ';
    return std::string(trim(out));
}
constexpr const wchar_t* kRequest = L"rebuild.txt";
constexpr const wchar_t* kFailure = L"failed.ini";
} // namespace

std::string Utf8(const fs::path& path) {
    const auto s = path.u8string();
    return {reinterpret_cast<const char*>(s.data()), s.size()};
}
fs::path FromUtf8(std::string_view text) {
    return std::u8string(reinterpret_cast<const char8_t*>(text.data()), text.size());
}
std::string ReadText(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

Detail ParseDetail(std::string_view text) {
    const auto s = lower(trim(text));
    return s == "high" ? Detail::High : s == "balanced" ? Detail::Balanced : Detail::Auto;
}
const char* Name(Detail detail) {
    return detail == Detail::High ? "high" : detail == Detail::Balanced ? "balanced" : "auto";
}

Settings Settings::Load(const fs::path& ini, const fs::path& own) {
    Settings s;
    for (const auto& file : {ini, skse::CustomIni(ini), GlobalSettings(), own}) {
        if (file.empty()) continue;
        CSimpleIniA in(true);
        if (in.LoadFile(file.c_str()) < 0) continue;
        constexpr auto section = "Cache";
        s.automatic = in.GetBoolValue(section, "AutoBuild", s.automatic);
        s.seasons = in.GetBoolValue(section, "BakeSeasons", s.seasons);
        s.visited = in.GetBoolValue(section, "AutoCookVisitedWorlds", s.visited);
        if (const char* v = in.GetValue(section, "Detail")) s.detail = ParseDetail(v);
        if (const char* v = in.GetValue(section, "CachePath"); v && *trim(v).data()) {
            const auto path = FromUtf8(trim(v));
            if (path.is_absolute()) s.location = path;
        }
        if (const char* v = in.GetValue(section, "Worlds"); v && !trim(v).empty()) {
            s.worlds.clear();
            s.discover = false;
            for (std::string_view rest = v; !rest.empty();) {
                const auto comma = rest.find(',');
                const auto name = trim(rest.substr(0, comma));
                // These end up on a command line.
                if (lower(name) == "auto") {
                    s.discover = true;
                } else if (worldName(name)) {
                    const auto id = lower(name);
                    // The other steps know this one by name.
                    auto world = id == "tamriel" || id == "0x3c" || id == "0x0000003c" || id == "0000003c" ? "Tamriel" : std::string(name);
                    if (std::ranges::none_of(s.worlds, [&](const auto& w) { return lower(w) == lower(world); }))
                        s.worlds.push_back(std::move(world));
                }
                if (comma == rest.npos) break;
                rest.remove_prefix(comma + 1);
            }
            if (s.discover || s.worlds.empty()) {
                auto defaults = Settings{}.worlds;
                for (auto& extra : s.worlds)
                    if (std::ranges::none_of(defaults, [&](const auto& w) { return lower(w) == lower(extra); }))
                        defaults.push_back(std::move(extra));
                s.worlds = std::move(defaults);
            }
        }
    }
    return s;
}

Game FindGame(const fs::path& folder) {
    Game g{folder / L"Data"};
    const wchar_t* suffix = isFile(folder / L"Galaxy64.dll") ? L" GOG" : isFile(folder / L"EOSSDK-Win64-Shipping.dll") ? L" EPIC" : L"";
    const auto local = knownFolder(FOLDERID_LocalAppData);
    const auto documents = knownFolder(FOLDERID_Documents) / L"My Games";
    for (const std::wstring name : {std::wstring(L"Skyrim Special Edition") + suffix, std::wstring(L"Skyrim Special Edition")}) {
        if (g.pluginLists.empty() && isFile(local / name / L"plugins.txt")) g.pluginLists = local / name;
        if (g.prefs.empty() && isFile(documents / name / L"SkyrimPrefs.ini")) g.prefs = documents / name / L"SkyrimPrefs.ini";
    }
    return g;
}

// A virtual file system answers questions about its handles with the virtual name. The memory manager
// still knows which file is mapped.
fs::path mappedPath(HANDLE file) {
    fs::path result;
    const auto section = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!section) return result;
    if (const auto view = MapViewOfFile(section, FILE_MAP_READ, 0, 0, 1)) {
        std::wstring name(32768, 0);
        name.resize(K32GetMappedFileNameW(GetCurrentProcess(), view, name.data(), DWORD(name.size())));
        wchar_t drives[512]{};
        if (!name.empty() && GetLogicalDriveStringsW(511, drives))
            for (const wchar_t* d = drives; *d && result.empty(); d += wcslen(d) + 1) {
                const wchar_t letter[]{d[0], L':', 0};
                wchar_t device[512]{};
                if (!QueryDosDeviceW(letter, device, 512)) continue;
                const std::wstring prefix = std::wstring(device) + L'\\';
                if (name.starts_with(prefix)) result = std::wstring(letter) + L'\\' + name.substr(prefix.size());
            }
        UnmapViewOfFile(view);
    }
    CloseHandle(section);
    return result;
}

fs::path PhysicalPath(const fs::path& file) {
    const auto readable = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      nullptr, OPEN_EXISTING, 0, nullptr);
    if (readable != INVALID_HANDLE_VALUE) {
        auto real = mappedPath(readable);
        CloseHandle(readable);
        if (!real.empty()) return real;
    }
    const auto h = CreateFileW(file.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    std::wstring name(1024, 0);
    auto n = GetFinalPathNameByHandleW(h, name.data(), DWORD(name.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (n > name.size()) {
        name.resize(n);
        n = GetFinalPathNameByHandleW(h, name.data(), DWORD(name.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    }
    CloseHandle(h);
    if (!n || n >= name.size()) return {};
    name.resize(n);
    if (name.starts_with(L"\\\\?\\UNC\\")) return L"\\\\" + name.substr(8);
    if (name.starts_with(L"\\\\?\\")) name.erase(0, 4);
    return name;
}

std::optional<ModOrganizer> FindModOrganizer(const Game& game) {
    if (!GetModuleHandleW(L"usvfs_x64.dll") || game.pluginLists.empty()) return {};
    const auto list = PhysicalPath(game.pluginLists / L"plugins.txt");
    if (list.empty()) return {};
    ModOrganizer m;
    const auto profile = list.parent_path(), profiles = profile.parent_path();
    m.base = profiles.parent_path();
    m.profile = Utf8(profile.filename());
    if (lower(Utf8(profiles.filename())) != "profiles" || !isFolder(m.base / L"mods") || !isFolder(m.base / L"overwrite") ||
        !isFile(profile / L"modlist.txt"))
        return {};
    // A list can keep its mods elsewhere and still have an empty folder here. This plugin is one of them.
    const auto own = PhysicalPath(game.data / L"SKSE" / L"Plugins" / L"SkyrimNanite.dll");
    const auto inside = lower(Utf8(own));
    if (!inside.starts_with(lower(Utf8(m.base / L"mods")) + '\\') &&
        !inside.starts_with(lower(Utf8(m.base / L"overwrite")) + '\\') &&
        !inside.starts_with(lower(Utf8(game.data)) + '\\'))
        return {};
    return m;
}

std::string ProfileId(const Game& game, const std::optional<ModOrganizer>& mo2) {
    const auto place = lower(Utf8(mo2 ? mo2->base / L"profiles" / FromUtf8(mo2->profile) : game.data.parent_path()));
    std::string name;
    for (const unsigned char c : mo2 ? mo2->profile : std::string("Skyrim"))
        if (std::isalnum(c) && c < 128) name += char(c);
        else if (!name.empty() && name.back() != '-') name += '-';
    while (name.ends_with('-')) name.pop_back();
    if (name.empty()) name = "Profile";
    if (name.size() > 32) name.resize(32);
    return std::format("{}-{:08x}", name, std::uint32_t(XXH64(place.data(), place.size(), 0)));
}

std::vector<std::string> SeasonsToBake(std::string_view text) {
    if (trim(text).empty()) return {};
    const auto chosen = value(text, "Settings", "Season Type");
    const auto type = chosen.empty() ? 5 : number(chosen); // As the plugin itself reads it.
    switch (type) {
    // Spring and summer look alike in the usual bake, which already is the green one.
    case 1: return {"win"};
    case 4: return {"aut"};
    case 5: return {"win", "aut"};
    default: return {};
    }
}
bool SimpleSnow(std::string_view text) { return value(text, "Display", "bEnableImprovedSnow") == "0"; }

Plan MakePlan(const Game& game, const Settings& settings) {
    Plan plan;
    plan.detail = settings.detail;
    plan.worlds = settings.worlds;
    plan.discover = settings.discover;
    plan.visited = settings.discover && settings.visited;
    plan.automatic = settings.automatic;
    // Like Mo2Profile::selectFiles, the game loads these masters whenever present,
    // even when plugins.txt omits them. Filter before hashing and scheduling so
    // both the launcher and builder agree on exactly which worlds to expect.
    std::erase_if(plan.worlds, [&](const auto& world) {
        const auto name = lower(world);
        return (name == "dlc2solstheimworld" && !isFile(game.data / L"Dragonborn.esm")) ||
               (name == "dlc01falmervalley" && !isFile(game.data / L"Dawnguard.esm"));
    });
    if (!game.prefs.empty()) plan.snow = SimpleSnow(ReadText(game.prefs));
    const auto plugins = game.data / L"SKSE" / L"Plugins";
    if (settings.seasons && isFile(plugins / L"po3_SeasonsOfSkyrim.dll"))
        plan.seasons = SeasonsToBake(ReadText(plugins / L"po3_SeasonsOfSkyrim.ini"));
    return plan;
}

namespace {
std::uint32_t localId(std::uint32_t id) {
    return id & ((id >> 24) == 0xfe ? 0xfffu : 0xffffffu);
}
bool valid(const Candidate& w) {
    return w.id && w.id < 0xff000000 && worldName(w.editor) && !w.owner.empty() && w.owner.size() <= 255 &&
           w.owner.find_first_of("\r\n\t\\/:") == w.owner.npos;
}
bool contains(std::span<const Candidate> list, const Candidate& w) {
    return std::ranges::any_of(list, [&](const auto& x) { return x.SameWorld(w); });
}
Candidates readList(const fs::path& file) {
    Candidates result;
    eachLine(ReadText(file), [&](std::string_view line) {
        if (line.size() < 12 || line[8] != '\t') return;
        Candidate w;
        auto [end, ec] = std::from_chars(line.data(), line.data() + 8, w.id, 16);
        const auto tab = line.find('\t', 9);
        if (ec != std::errc{} || end != line.data() + 8 || tab == line.npos) return;
        w.editor = line.substr(9, tab - 9);
        w.owner = line.substr(tab + 1);
        if (valid(w) && !contains(result, w)) result.push_back(std::move(w));
    });
    return result;
}
void writeList(const fs::path& file, std::span<const Candidate> worlds) {
    std::string text;
    for (const auto& w : worlds)
        if (valid(w)) text += std::format("{:08X}\t{}\t{}\r\n", w.id, w.editor, w.owner);
    writeText(file, text);
}
struct Visit { fs::path profile; Candidate world; };
void CALLBACK recordVisit(PTP_CALLBACK_INSTANCE, void* raw) noexcept {
    std::unique_ptr<Visit> visit(static_cast<Visit*>(raw));
    try {
        static std::mutex writing;
        const std::lock_guard lock(writing);
        auto visits = LoadVisits(visit->profile);
        if (contains(visits, visit->world)) return;
        visits.push_back(std::move(visit->world));
        SaveVisits(visit->profile, visits);
    } catch (...) {
        // A read-only or full drive must never interrupt play.
        OutputDebugStringW(L"SkyrimNanite: could not save a visited world.\n");
    }
}
} // namespace

bool Candidate::SameWorld(const Candidate& other) const {
    return localId(id) == localId(other.id) && lower(owner) == lower(other.owner) && lower(editor) == lower(other.editor);
}
Candidates LoadCandidates(const fs::path& build) { return readList(build / L"visit_candidates.txt"); }
void SaveCandidates(const fs::path& build, std::span<const Candidate> worlds) {
    writeList(build / L"visit_candidates.txt", worlds);
}
Candidates LoadVisits(const fs::path& profile) { return readList(profile / L"visited_worlds.txt"); }
void SaveVisits(const fs::path& profile, std::span<const Candidate> worlds) {
    writeList(profile / L"visited_worlds.txt", worlds);
}
bool QueueVisit(const fs::path& profile, const Candidate& world) noexcept try {
    if (profile.empty() || !valid(world)) return false;
    auto* visit = new Visit{profile, world};
    if (TrySubmitThreadpoolCallback(recordVisit, visit, nullptr)) return true;
    delete visit;
    return false;
} catch (...) { return false; }

Selection SelectWorlds(const Plan& plan, const std::vector<world::WorldspaceSummary>& worlds,
                       std::span<const Candidate> visits) {
    Selection result;
    if (!plan.discover) return result;
    std::unordered_set<std::uint32_t> selected;
    for (const auto& spec : plan.worlds) {
        try { selected.insert(world::ResolveWorldspaceSpec(worlds, spec)); }
        catch (const std::runtime_error&) {} // The explicit cook will report a missing or ambiguous world.
    }
    // Order from EnumerateWorldspaces: Tamriel, then most active references first.
    // Empty padding can add thousands of grid cells. Require authored LAND and placements.
    unsigned automatic = 0;
    for (const auto& w : worlds) {
        if (!w.hasLodCandidate || (w.flags & 0x30u) || w.landCellCount < 64 || w.refCount < 1000) continue;
        Candidate c{w.formId, w.editorId, w.ownerPlugin};
        if (!valid(c)) continue;
        const bool visited = plan.visited && contains(visits, c);
        if (visited) result.visited.push_back(c);
        if (selected.contains(c.id)) continue;
        const bool large = w.landCellCount >= 512 && w.refCount >= 25000 && automatic < 3;
        if (large) ++automatic;
        if (large || visited) result.cook.push_back(c);
        else if (plan.visited) result.remaining.push_back(c);
    }
    return result;
}

std::uint64_t InputKey(const Game& game, const Plan& plan) {
    Key key;
    key.Text(kBuildFormat);
    key.Text(Name(plan.detail));
    key.Number(plan.snow);
    if (plan.discover) {
        key.Text("auto-worlds-1");
        key.Number(plan.visited);
    }
    for (const auto* names : {&plan.seasons, &plan.worlds}) {
        key.Number(names->size());
        for (const auto& name : *names) key.Text(lower(name));
    }
    // The order of all plugins and which of them load. Comments and line endings do not matter.
    for (const auto& file : {game.pluginLists / L"plugins.txt", game.data.parent_path() / L"Skyrim.ccc"}) {
        key.Number(0);
        eachLine(ReadText(file), [&](std::string_view line) {
            if (line.front() != '#' && line.front() != ';') key.Text(lower(line));
        });
    }
    // Directory order differs between file systems.
    std::set<std::string> names;
    const auto add = [&](std::wstring_view name, std::uint64_t size, std::uint64_t written, bool content) {
        auto text = lower(Utf8(fs::path(name)));
        if (content) text += std::format("|{}|{}", size, written);
        names.insert(std::move(text));
    };
    // Some lists have a plugin that writes these again at every start, unchanged and with a new date.
    const auto addText = [&](const fs::path& folder, std::wstring_view name) {
        const auto text = ReadText(folder / name);
        add(std::format(L"{}|{:016x}", name, XXH64(text.data(), text.size(), 0)), 0, 0, false);
    };
    // A changed plugin or archive that the bake used is found through world.ssrc. This only has to notice new ones.
    list(game.data / L"*", [&](std::wstring_view name, std::uint64_t size, std::uint64_t written) {
        const auto text = lower(Utf8(fs::path(name)));
        if (text.ends_with(".bsa") || text.ends_with(".esp") || text.ends_with(".esm") || text.ends_with(".esl"))
            add(name, size, written, false);
        else if (text.ends_with(".ini") && text.contains("_swap")) addText(game.data, name);
    });
    if (!plan.seasons.empty())
        list(game.data / L"Seasons" / L"*.ini", [&](std::wstring_view name, std::uint64_t, std::uint64_t) {
            // Rewritten with every save.
            if (lower(Utf8(fs::path(name))) != "serialization.ini") addText(game.data / L"Seasons", name);
        });
    const auto plugins = game.data / L"SKSE" / L"Plugins";
    for (const auto* dll : {L"po3_BaseObjectSwapper.dll", L"po3_SeasonsOfSkyrim.dll"})
        list(plugins / dll, [&](std::wstring_view name, std::uint64_t size, std::uint64_t written) { add(name, size, written, true); });
    key.Number(names.size());
    for (const auto& name : names) key.Text(name);
    if (!plan.seasons.empty()) {
        // The whole file, since most of it decides what is swapped. The plugin rewrites it unchanged.
        eachLine(ReadText(plugins / L"po3_SeasonsOfSkyrim.ini"), [&](std::string_view line) {
            if (line.front() != '#' && line.front() != ';') key.Text(lower(line));
        });
    }
    std::uint64_t cells = 0, bytes = 0, newest = 0;
    list(game.data / L"Grass" / L"*.cgid", [&](std::wstring_view, std::uint64_t size, std::uint64_t written) {
        ++cells;
        bytes += size;
        newest = std::max(newest, written);
    });
    key.Number(cells);
    key.Number(bytes);
    key.Number(newest);
    return key.Value();
}

fs::path UserFolder() {
    // Tests and automation keep their files away from the real ones.
    wchar_t own[1024]{};
    if (const auto n = GetEnvironmentVariableW(L"SKYRIMNANITE_USER_FOLDER", own, 1024); n && n < 1024) return own;
    return knownFolder(FOLDERID_LocalAppData) / L"SkyrimNanite";
}
fs::path OwnSettings(std::string_view id) { return UserFolder() / FromUtf8(std::string(id) + ".ini"); }
fs::path GlobalSettings() { return UserFolder() / L"settings.ini"; }

std::uint64_t FreeSpace(const fs::path& folder) {
    for (auto p = folder; !p.empty(); p = p.parent_path()) {
        ULARGE_INTEGER free{};
        if (isFolder(p)) return GetDiskFreeSpaceExW(p.c_str(), &free, nullptr, nullptr) ? free.QuadPart : 0;
        if (p == p.parent_path()) break;
    }
    return 0;
}
std::uint64_t SpaceNeeded(Detail detail) { return (detail == Detail::Balanced ? 6 : 12) * kGiB; }

bool Representable(const fs::path& folder) {
    wchar_t page[8]{};
    GetLocaleInfoEx(LOCALE_NAME_SYSTEM_DEFAULT, LOCALE_IDEFAULTANSICODEPAGE, page, 8);
    const auto code = UINT(_wtoi(page));
    if (!code || code == CP_UTF8) return true;
    BOOL replaced{};
    const auto& text = folder.native();
    return WideCharToMultiByte(code, WC_NO_BEST_FIT_CHARS, text.data(), int(text.size()), nullptr, 0, nullptr, &replaced) > 0 &&
           !replaced;
}

fs::path PickDrive(const std::vector<Drive>& drives) {
    for (const auto& drive : drives)
        if (drive.free >= kComfortable) return drive.folder;
    const auto best = std::ranges::max_element(drives, {}, &Drive::free);
    return best == drives.end() ? fs::path{} : best->folder;
}

bool Writable(const fs::path& folder) {
    auto place = folder;
    while (!isFolder(place) && place != place.parent_path()) place = place.parent_path();
    const auto h = CreateFileW(place.c_str(), FILE_ADD_SUBDIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    return true;
}

fs::path ChooseDrive(const std::vector<Drive>& usual, const OtherDrives& others, std::string_view id) {
    const auto built = [&](const std::vector<Drive>& drives) {
        const auto found = std::ranges::find_if(drives, [&](const Drive& d) { return LoadRecord(d.folder / FromUtf8(id)).has_value(); });
        return found == drives.end() ? fs::path{} : found->folder;
    };
    if (auto folder = built(usual); !folder.empty()) return folder;
    auto rest = others();
    if (auto folder = built(rest); !folder.empty()) return folder;
    std::ranges::stable_sort(rest, std::ranges::greater{}, &Drive::free);
    auto all = usual;
    all.insert(all.end(), rest.begin(), rest.end());
    return PickDrive(all);
}

fs::path ChooseLocation(const Settings& settings, const fs::path& gameFolder, std::string_view id) {
    if (!settings.location.empty()) return settings.location;
    std::vector<Drive> usual;
    const auto offer = [](std::vector<Drive>& drives, const fs::path& folder) {
        if (Representable(folder)) drives.push_back({folder, FreeSpace(folder)});
    };
    offer(usual, UserFolder() / L"Cache");
    offer(usual, gameFolder.root_path() / L"SkyrimNaniteCache");
    return ChooseDrive(usual, [&] {
        std::vector<Drive> others;
        const auto letters = GetLogicalDrives();
        for (int i = 0; i < 26; ++i) {
            const fs::path root = std::wstring{wchar_t(L'A' + i), L':', L'\\'};
            if (!(letters >> i & 1) || GetDriveTypeW(root.c_str()) != DRIVE_FIXED) continue;
            if (lower(Utf8(root)) == lower(Utf8(gameFolder.root_path()))) continue;
            if (const auto folder = root / L"SkyrimNaniteCache"; Writable(folder)) offer(others, folder);
        }
        return others;
    }, id);
}

std::optional<Record> LoadRecord(const fs::path& folder) {
    const auto text = ReadText(folder / L"cache.ini");
    Record r;
    r.build = value(text, "Cache", "Build");
    if (r.build.empty() || r.build.find_first_of("\\/:.") != r.build.npos || !isFolder(folder / FromUtf8(r.build))) return {};
    r.key = number(value(text, "Cache", "Key"), 16);
    r.detail = ParseDetail(value(text, "Cache", "Detail"));
    r.rebuiltFor = value(text, "Cache", "RebuiltFor");
    r.bytes = number(value(text, "Cache", "Bytes"));
    r.seconds = std::uint32_t(number(value(text, "Cache", "Seconds")));
    r.failedMeshes = std::uint32_t(number(value(text, "Cache", "MissingMeshes")));
    r.failedPlacements = std::uint32_t(number(value(text, "Cache", "MissingPlacements")));
    r.finished = value(text, "Cache", "Finished");
    return r;
}
void SaveRecord(const fs::path& folder, const Record& r) {
    writeText(folder / L"cache.ini",
              std::format("; Written by SkyrimNanite. Delete this folder to build the distance again.\r\n[Cache]\r\nBuild={}\r\n"
                          "Key={:016x}\r\nDetail={}\r\nRebuiltFor={}\r\nBytes={}\r\nSeconds={}\r\nMissingMeshes={}\r\n"
                          "MissingPlacements={}\r\nFinished={}\r\n",
                          r.build, r.key, Name(r.detail), oneLine(r.rebuiltFor), r.bytes, r.seconds, r.failedMeshes,
                          r.failedPlacements, r.finished));
}
std::optional<Failure> LoadFailure(const fs::path& folder) {
    const auto text = ReadText(folder / kFailure);
    const auto key = value(text, "Failed", "Key");
    // A fixed builder can retry even when its successful outputs use the same cache format.
    if (key.empty() || value(text, "Failed", "Version") != skse::diagnostics::Version()) return {};
    return Failure{number(key, 16), std::string(value(text, "Failed", "Message"))};
}
void SaveFailure(const fs::path& folder, const Failure& f) {
    writeText(folder / kFailure, std::format("[Failed]\r\nVersion={}\r\nKey={:016x}\r\nMessage={}\r\n",
                                           skse::diagnostics::Version(), f.key, oneLine(f.message)));
}
std::string RebuildReason(const fs::path& folder) { return oneLine(ReadText(folder / kRequest)); }
void RequestRebuild(const fs::path& folder, std::string_view reason) { writeText(folder / kRequest, oneLine(reason)); }
bool ReportMismatch(const fs::path& folder, std::string_view reason) {
    // Building again for the same reason would end up here again.
    if (const auto record = LoadRecord(folder); !record || record->rebuiltFor == oneLine(reason)) return false;
    if (RebuildReason(folder).empty()) RequestRebuild(folder, reason);
    return true;
}
void ClearRequests(const fs::path& folder) {
    DeleteFileW((folder / kRequest).c_str());
    DeleteFileW((folder / kFailure).c_str());
}

std::vector<fs::path> WorldFolders(const fs::path& build) {
    std::vector<fs::path> found;
    std::error_code ec;
    for (const auto& world : fs::directory_iterator(build, ec)) {
        if (!isFile(world.path() / L"world.ssrc")) continue;
        found.push_back(world.path());
        for (const auto* season : {L"win", L"spr", L"sum", L"aut"})
            if (isFile(world.path() / season / L"world.ssrc")) found.push_back(world.path() / season);
    }
    std::ranges::sort(found);
    return found;
}

namespace {
// The first input of a build that is not what it was. Empty if nothing changed.
std::string firstChange(const Game& game, const fs::path& build) try {
    const auto worlds = WorldFolders(build);
    if (worlds.empty()) return "The build is incomplete";
    std::vector<std::future<pipeline::ProfileSources>> loading;
    for (const auto& world : worlds)
        loading.push_back(std::async(std::launch::async, [&world] { return pipeline::LoadProfileSources(world / L"world.ssrc"); }));
    // The seasons share nearly all of their files with the usual world. Look each one up once.
    pipeline::ProfileSources all;
    std::unordered_set<std::uint64_t> seen;
    for (auto& world : loading) {
        auto sources = world.get();
        for (const auto group : {&pipeline::ProfileSources::plugins, &pipeline::ProfileSources::archives, &pipeline::ProfileSources::assets})
            for (auto& e : sources.*group) {
                const std::uint64_t identity[]{XXH64(e.path.data(), e.path.size(), 0), e.size, e.written};
                if (seen.insert(XXH64(identity, sizeof(identity), 0)).second) (all.*group).push_back(std::move(e));
            }
    }
    return pipeline::FirstChangedSource(all, game.data);
} catch (const std::exception& e) {
    return e.what();
}
} // namespace

Verdict Inspect(const Game& game, const Plan& plan, const fs::path& folder) {
    Verdict v;
    // Skyrim waits for this, so the lists and the files are looked at side by side.
    auto key = std::async(std::launch::async, [&] { return InputKey(game, plan); });
    const auto request = RebuildReason(folder);
    const auto record = LoadRecord(folder);
    std::string changed;
    if (record && request.empty()) changed = firstChange(game, folder / FromUtf8(record->build));
    v.key = key.get();
    if (const auto failure = LoadFailure(folder); failure && failure->key == v.key && request.empty()) v.failed = failure->message;
    if (!record) {
        v.reason = "There is no build for this profile yet";
        return v;
    }
    v.build = folder / FromUtf8(record->build);
    if (!request.empty()) {
        v.reason = request;
        return v;
    }
    if (record->key != v.key) {
        v.reason = "Your mods, load order or settings changed";
        return v;
    }
    v.reason = std::move(changed);
    if (v.reason.empty() && plan.automatic && plan.visited && v.failed.empty()) {
        const auto visits = LoadVisits(folder);
        if (!visits.empty())
            for (const auto& w : LoadCandidates(v.build))
                if (contains(visits, w) && !isFile(v.build / FromUtf8(std::format("{:08X}", w.id)) / L"world.ssrc"))
                    v.additions.push_back(w);
        if (!v.additions.empty()) v.reason = visitReason;
    }
    return v;
}
} // namespace snan::autocook
