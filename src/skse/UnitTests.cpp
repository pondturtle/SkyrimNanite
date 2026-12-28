#include "GroundFade.h"
#include "HookTargets.h"
#include "viewer/ThinGrass.h"
#include "ActiveCellMask.h"
#include "ParentLod.h"
#include "Config.h"
#include "DistantHandoff.h"
#include "FrameBenchmark.h"
#include "FrameHitch.h"
#include "GrassHandoff.h"
#include "ObjectHandoff.h"
#include "SeasonTracker.h"
#include "SessionDiagnostics.h"
#include "ReadbackBudget.h"
#include "WorldLoader.h"
#include <semaphore>
#include "ImageFogHistory.h"
#include "EnbExterior.h"
#include <limits>
#include "ActiveStaticShadowRegistry.h"
#include "D3D11StateGuard.h"
#include "RuntimeBackend.h"
#include "NaniteRuntimeBackend.h"
#include "pipeline/WorldCooker.h"
#include "world/WorldCacheFormat.h"
#include <bit>
#include "PhotoControls.h"
#include "../../tests/TestHostShaders.inl"
#include "TerrainNodeGuards.h"
#include "WaterReflection.h"
#include "viewer/NativeLighting.h"
#include "viewer/TerrainLighting.h"
#include <catch2/catch_test_macros.hpp>
#include <d3dcompiler.h>
#include <format>
#include <fstream>

using namespace snan::skse;
using Microsoft::WRL::ComPtr;

TEST_CASE("Deferred pass ownership survives only a verified Community Shaders chain", "[deferred-ownership]") {
    // Only module identities are used. No shader loader, trampoline or device.
    int modules[4]{};
    const auto cs = reinterpret_cast<HMODULE>(&modules[0]);
    const auto terrain = reinterpret_cast<HMODULE>(&modules[1]);
    const auto game = reinterpret_cast<HMODULE>(&modules[2]);
    const auto self = reinterpret_cast<HMODULE>(&modules[3]);
    snan::viewer::DeferredPassOwnership pass;
    // The anchor stays with the game unless a section says otherwise, so only the call itself counts.
    const auto owns = [&](HMODULE renderer, HMODULE site, bool plugin, HMODULE anchor) {
        return pass.OwnsCall({.renderer = renderer, .game = game, .self = self, .site = site, .anchor = anchor, .sitePlugin = plugin});
    };
    const auto dormant = [&](HMODULE renderer, HMODULE site, HMODULE anchor) {
        return pass.Dormant({.renderer = renderer, .game = game, .self = self, .site = site, .anchor = anchor});
    };
    SECTION("Direct CS at DataLoaded also works without the earlier observation") {
        CHECK(owns(cs, cs, true, cs));
        CHECK(owns(cs, cs, false, game));
        CHECK_FALSE(owns(cs, terrain, true, game));
        CHECK_FALSE(dormant(cs, cs, cs));
    }
    SECTION("A later SKSE plugin wraps the CS call observed at PostPostLoad") {
        pass.ObservePostPostLoad(cs, cs);
        CHECK(owns(cs, terrain, true, game));
        CHECK_FALSE(owns(cs, game, false, game));
        CHECK_FALSE(owns(cs, nullptr, true, game));
        CHECK_FALSE(owns(nullptr, terrain, true, game));
        CHECK_FALSE(owns(game, terrain, true, terrain));
    }
    SECTION("The other call that CS patches shows that it is behind a third mod") {
        // Also for a mod that was there before our own look at PostPostLoad, and for one that is no SKSE plugin.
        pass.ObservePostPostLoad(cs, terrain);
        CHECK(owns(cs, terrain, true, cs));
        CHECK(owns(cs, terrain, false, cs));
        CHECK_FALSE(owns(cs, terrain, true, terrain));
        CHECK_FALSE(owns(cs, terrain, true, nullptr));
        // Not for a call that went back to the game, our own hook, an unknown stub or a missing renderer.
        CHECK_FALSE(owns(cs, game, false, cs));
        CHECK_FALSE(owns(cs, self, true, cs));
        CHECK_FALSE(owns(cs, nullptr, false, cs));
        CHECK_FALSE(owns(nullptr, terrain, true, nullptr));
        CHECK_FALSE(dormant(cs, terrain, cs));
        CHECK_FALSE(dormant(cs, game, cs));
    }
    SECTION("CS that turned its own hooks off is refused and recognized") {
        // As without EngineFixes.dll: it is loaded, and both calls are still the game's.
        pass.ObservePostPostLoad(cs, game);
        CHECK_FALSE(owns(cs, game, false, game));
        CHECK(dormant(cs, game, game));
        CHECK_FALSE(dormant(nullptr, game, game));
        CHECK_FALSE(dormant(cs, nullptr, nullptr));
        // Another mod at the call does not make it a deferred pass.
        CHECK_FALSE(owns(cs, terrain, true, game));
    }
    SECTION("ENB with a dormant CS DLL has no deferred pass") {
        pass.ObservePostPostLoad(cs, game);
        const bool owned = owns(cs, terrain, true, game);
        CHECK_FALSE(owned);
        LightingFallback lighting;
        lighting.SetHost({.loaded = true, .enb = true, .ownsPass = owned});
        CHECK_FALSE(lighting.CommunityShaders());
    }
}

TEST_CASE("A hooked call is followed to its module through every known kind of stub", "[deferred-ownership]") {
    using namespace snan::skse::safe_hook;
    constexpr std::size_t size = 4096;
    struct Code {
        std::uint8_t* at = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        ~Code() { VirtualFree(at, 0, MEM_RELEASE); }
        std::uintptr_t Address(std::size_t offset) const { return reinterpret_cast<std::uintptr_t>(at + offset); }
        void Write(std::size_t offset, std::initializer_list<int> bytes) {
            for (const int b : bytes) at[offset++] = static_cast<std::uint8_t>(b);
        }
        void Relative(std::size_t offset, int opcode, std::size_t to) {
            const auto rel = static_cast<std::int32_t>(to) - static_cast<std::int32_t>(offset + 5);
            Write(offset, {opcode});
            std::memcpy(at + offset + 1, &rel, 4);
        }
        void Absolute(std::size_t offset, std::initializer_list<int> before, std::uintptr_t to, std::initializer_list<int> after = {}) {
            Write(offset, before);
            std::memcpy(at + offset + before.size(), &to, 8);
            Write(offset + before.size() + 8, after);
        }
    } code;
    REQUIRE(code.at);
    const auto system = GetModuleHandleW(L"ntdll.dll");
    const auto target = reinterpret_cast<std::uintptr_t>(GetProcAddress(system, "NtClose"));
    REQUIRE(target);
    code.Relative(0, 0xE8, 64);
    CHECK(DirectCallTarget(code.Address(0)) == code.Address(64));
    CHECK(CallOwner(code.Address(0)) == nullptr); // Nothing at the stub yet.

    SECTION("jmp [rip], as SKSE's trampoline and Community Shaders write it") {
        code.Absolute(64, {0xFF, 0x25, 0, 0, 0, 0}, target);
        CHECK(EntryJumpTarget(code.Address(64)) == target);
    }
    SECTION("mov rax, imm64; jmp rax") { code.Absolute(64, {0x48, 0xB8}, target, {0xFF, 0xE0}); }
    SECTION("mov r10, imm64; jmp r10") { code.Absolute(64, {0x49, 0xBA}, target, {0x41, 0xFF, 0xE2}); }
    SECTION("mov r11, imm64; jmp r11") { code.Absolute(64, {0x49, 0xBB}, target, {0x41, 0xFF, 0xE3}); }
    SECTION("the shortest form at the very end of its memory") {
        code.Relative(0, 0xE8, size - 12);
        code.Absolute(size - 12, {0x48, 0xB8}, target, {0xFF, 0xE0});
    }
    SECTION("one mod in front of another") {
        code.Relative(64, 0xE9, 128);
        code.Absolute(128, {0x49, 0xBB}, code.Address(192), {0x41, 0xFF, 0xE3});
        code.Absolute(192, {0xFF, 0x25, 0, 0, 0, 0}, target);
    }
    CHECK(CallOwner(code.Address(0)) == system);

    // What is not such a call or stub has no owner, and a circle ends.
    code.Relative(0, 0xE8, 64);
    code.Absolute(64, {0x48, 0xB8}, target, {0xFF, 0xE1}); // jmp rcx
    CHECK(CallOwner(code.Address(0)) == nullptr);
    code.Absolute(64, {0x49, 0xBA}, target, {0x41, 0xFF, 0xE3}); // loads r10, jumps to r11
    CHECK(CallOwner(code.Address(0)) == nullptr);
    code.Absolute(64, {0x48, 0xB8}, 16, {0xFF, 0xE0});
    CHECK(CallOwner(code.Address(0)) == nullptr);
    code.Relative(64, 0xE9, 128);
    code.Relative(128, 0xE9, 64);
    CHECK(CallOwner(code.Address(0)) == nullptr);
    code.Relative(0, 0xE9, 64);
    CHECK(CallOwner(code.Address(0)) == nullptr);
    CHECK(CallOwner(0) == nullptr);
    CHECK(FormatEntryBytesHex(code.Address(0), 2) == "E9 3B");
    CHECK(FormatEntryBytesHex(16, 2) == "<unreadable>");
}

TEST_CASE("Open Shaders keeps its runtime switch for linear lighting and compiles without a warning", "[community-lighting]") {
    namespace fs = std::filesystem;
    struct Folder {
        fs::path path = fs::current_path() / ("open-shaders-" + std::to_string(GetCurrentProcessId()));
        ~Folder() { std::error_code ec; fs::remove_all(path, ec); }
    } folder;
    const auto host = folder.path / "Shaders", plugin = folder.path / "SKSE/SkyrimNanite";
    const auto settings = folder.path / "SKSE/CommunityShaders/SettingsUser.json";
    const auto shaders = fs::path(PROJECT_ROOT) / "src/viewer/Shaders";
    fs::create_directories(host);
    fs::create_directories(plugin / "Shaders");
    fs::create_directories(settings.parent_path());
    fs::copy_file(shaders / "NativeSurface.hlsli", plugin / "Shaders/NativeSurface.hlsli");
    WriteOpenShadersHost(host);
    std::string error, warnings;
    UINT mipBiasRow = 36;
    // The macros of the real build, checked in front of the real shader.
    const auto compile = [&](std::string_view contract) {
        std::ofstream(plugin / "Shaders/CommunityLighting.hlsl") << contract << '\n' << std::ifstream(shaders / "CommunityLighting.hlsl").rdbuf();
        error = warnings = {};
        return snan::viewer::CompileCommunityLighting(plugin, host, mipBiasRow, &error, &warnings).has_value();
    };
    constexpr auto dynamic = R"(
#if !defined(SNAN_DYNAMIC_LL) || !defined(SNAN_COLOR_MANAGEMENT) || !defined(SNAN_TONEMAP_OWNER) || !defined(GRASS_LIGHTING) || !defined(IBL)
#error Expected Open Shaders with all of its features
#endif
#if defined(ENABLE_LL) || defined(ENABLE_ACESCG)
#error The host defines these itself
#endif)";
    for (const auto* json : {"{}", R"({"General":{"Post Processing Mode":"PostProcessing"},"Linear Lighting":{"enableACEScg":true}})",
                             R"({"Disable at Boot":{"LinearLighting":true}})"}) {
        CAPTURE(json);
        std::ofstream(settings) << json;
        const bool compiled = compile(dynamic);
        INFO(error);
        REQUIRE(compiled);
        CHECK(warnings == "");
        CHECK(error == "");
        CHECK(mipBiasRow == 0);
    }
    // Before 2.27 there was no adapter.
    fs::rename(host / "Common/ColorManagement.hlsli", host / "adapter");
    const bool older = compile("#if !defined(SNAN_DYNAMIC_LL) || defined(SNAN_COLOR_MANAGEMENT)\n#error Expected Open Shaders without the adapter\n#endif");
    INFO(error);
    REQUIRE(older);
    CHECK(warnings == "");
    fs::rename(host / "adapter", host / "Common/ColorManagement.hlsli");
    // The same headers taken for Community Shaders 2.x. This is what 0.2.4 did.
    std::string color{std::istreambuf_iterator<char>(std::ifstream(host / "Common/Color.hlsli").rdbuf()), {}};
    const auto name = color.find("float3 DiffuseToWorking(");
    REQUIRE(name != color.npos);
    std::ofstream(host / "Common/Color.hlsli") << color.insert(name + 6, " ");
    std::ofstream(settings) << "{}";
    CHECK_FALSE(compile("#if defined(SNAN_DYNAMIC_LL) || !defined(ENABLE_LL)\n#error Expected the compile time switch\n#endif"));
    CHECK(error.contains("ENABLE_LL"));
    CHECK(error.contains("DiffuseToWorking"));
    // Community Shaders 2.x itself keeps its compile time switch.
    for (const auto* feature : {"IBL", "GrassLighting"}) fs::remove_all(host / feature);
    WriteTestHostShaders(host / "Common");
    std::ofstream(host / "Common/ColorManagement.hlsli") << '\n'; // Its Color.hlsli has everything.
    const bool community = compile("#if defined(SNAN_DYNAMIC_LL) || !defined(ENABLE_LL)\n#error Expected Community Shaders\n#endif");
    INFO(error);
    CHECK(community);
}

TEST_CASE("Session support block contains the selected renderer and excludes profile paths", "[stability]") {
    diagnostics::Session session;
    session.runtime = "1.6.1170.0 (AE)";
    session.gpu = "RTX test";
    session.vramMiB = 16384;
    session.world = 60;
    session.dataset = 60;
    session.worldName = "Tamriel";
    session.host = "CS 2.1.3.0";
    session.lighting = "Linear Lighting=runtime ACEScg=true";
    session.recipe = R"(C:\Users\private user\cache\High)";
    session.bos = "3.4.1.1";
    session.swaps = 18742;
    for (const auto* mode : {"HW", "NVAPI", "SM5"}) {
        session.raster = mode;
        const auto message = session.Format();
        CHECK(message.starts_with("[Session Summary]\n"));
        CHECK(message.find("[Session Summary]", 1) == message.npos);
        CHECK(message.contains("SkyrimNanite " + diagnostics::Version()));
        CHECK(message.contains("Skyrim 1.6.1170.0 (AE)"));
        CHECK(message.contains("GPU RTX test | VRAM 16384 MiB"));
        CHECK(message.contains("CS 2.1.3.0 | Linear Lighting=runtime ACEScg=true"));
        CHECK(message.contains(std::string("SoftwareRaster=") + mode));
        CHECK(message.contains("High | World Tamriel (0000003C)"));
        CHECK(message.contains("BOS 3.4.1.1 | Active swaps (registered rules)=18742"));
        CHECK_FALSE(message.contains("private user"));
        CHECK_FALSE(message.contains("C:"));
    }
    session.recipe = "C:/Users/Alice/build\nfake";
    session.swaps.reset();
    CHECK(session.Format().contains("build fake"));
    CHECK_FALSE(session.Format().contains("Alice"));
    CHECK(diagnostics::Label("C:/Users/Alice") == "<redacted>");
    CHECK(session.Format().ends_with("=unknown"));
    CHECK(diagnostics::RedactProfiles(R"(C:\Users\Test User\file and D:/USERS/Other/log)") ==
          R"(C:\Users\<redacted>\file and D:/USERS/<redacted>/log)");
    CHECK(diagnostics::RedactProfiles("Data/SKSE/Plugins") == "Data/SKSE/Plugins");
    CHECK(diagnostics::RedactProfiles(R"(C:\\Users\\Private\\log)") == R"(C:\\Users\\<redacted>\\log)");
}

TEST_CASE("Community Shaders settings distinguish disabled, dynamic, and unavailable lighting", "[stability]") {
    using diagnostics::HostLighting;
    CHECK(HostLighting("") == "Linear Lighting=unknown ACEScg=unknown");
    CHECK(HostLighting(R"({"General":{"Post Processing Mode":"PostProcessing"}})") ==
          "Linear Lighting=runtime ACEScg=false (settings)");
    CHECK(HostLighting(R"({"Linear Lighting":{"enableACEScg": true}})") ==
          "Linear Lighting=runtime ACEScg=true (settings)");
    CHECK(HostLighting(R"({"Disable at Boot":{"LinearLighting":1},"Linear Lighting":{"enableACEScg":true}})") ==
          "Linear Lighting=disabled ACEScg=false (settings)");
    CHECK(HostLighting(R"({"Disable at Boot":{"PostProcessing":true}})") ==
          "Linear Lighting=disabled ACEScg=false (settings)");
}

TEST_CASE("BOS support counts resolved swaps only, and never invents a missing count", "[stability]") {
    constexpr auto log = "[time] 777 swaps found\r\n[time] ************RESULT************\r\n"
                         "[time] 507 form-form swaps\r\n[time] 509 conditional form swaps\r\n"
                         "[time] 17726 ref-form swaps\r\n[time] 1065 ref property overrides\r\n"
                         "[time] **********CONFLICTS***********\r\n[time] 88 swaps\r\n";
    CHECK(diagnostics::RegisteredSwaps(log) == 18742);
    CHECK_FALSE(diagnostics::RegisteredSwaps("10 swaps found"));
    CHECK_FALSE(diagnostics::RegisteredSwaps("**RESULT**\n100 form-form swaps\n"));
    CHECK_FALSE(diagnostics::RegisteredSwaps("**RESULT**\ninvalid swaps\n****END****"));
    CHECK(diagnostics::RegisteredSwaps("**RESULT**\n0 ref-form swaps\n****END****") == 0);
}

TEST_CASE("The stall timer emits once after twelve seconds and rearms on progress", "[stability]") {
    using namespace diagnostics;
    StallDetector detector;
    const auto stalled = StallDetector::Sample(2000, Phase::Cells);
    CHECK_FALSE(detector.Poll(30000, 0, false));
    CHECK_FALSE(detector.Poll(1999, stalled, false));
    CHECK_FALSE(detector.Poll(14000, stalled, false));
    CHECK(detector.Poll(14001, stalled, false));
    CHECK_FALSE(detector.Poll(54000, stalled, false));
    const auto menu = StallDetector::Sample(54000, Phase::Between);
    CHECK_FALSE(detector.Poll(99000, menu, true));
    const auto loading = StallDetector::Sample(99001, Phase::Transition);
    CHECK_FALSE(detector.Poll(150000, loading, true));
    const auto resumed = StallDetector::Sample(150000, Phase::Upload);
    CHECK_FALSE(detector.Poll(150001, resumed, false));
    CHECK(detector.Poll(162001, resumed, false));
    CHECK_FALSE(detector.Poll(180000, resumed, false));
}

TEST_CASE("A background or minimized game gets a full stall timeout on return", "[stability]") {
    using namespace diagnostics;
    StallDetector detector;
    const auto sample = StallDetector::Sample(1000, Phase::Between);
    CHECK_FALSE(detector.Poll(2000, sample, false, true));
    CHECK_FALSE(detector.Poll(3000, sample, false, false));
    CHECK_FALSE(detector.Poll(60000, sample, false, false));
    CHECK_FALSE(detector.Poll(61000, sample, false, true));
    CHECK_FALSE(detector.Poll(73000, sample, false, true));
    CHECK(detector.Poll(73001, sample, false, true));
    CHECK_FALSE(detector.Poll(74000, sample, false, false));
    CHECK_FALSE(detector.Poll(80000, sample, false, true));
    CHECK_FALSE(detector.Poll(93000, sample, false, true));
    CHECK(detector.Poll(106000, StallDetector::Sample(93500, Phase::Render), false, true));
}

TEST_CASE("Frame ownership and form-map lifetime are preserved across worker callbacks", "[stability]") {
    CHECK(diagnostics::OwnsFrame(7, 7, 3));
    CHECK_FALSE(diagnostics::OwnsFrame(3, 7, 3));
    CHECK(diagnostics::OwnsFrame(3, 0, 3));
    CHECK_FALSE(diagnostics::OwnsFrame(4, 0, 3));
    struct Guard {
        bool& held;
        explicit Guard(bool& value) : held(value) { held = true; }
        ~Guard() { held = false; }
    };
    bool held{};
    auto owner = std::make_shared<int>(42);
    const auto ref = diagnostics::PinUnderLock<Guard>(held, [&] {
        CHECK(held);
        return owner.get();
    }, [&](int* raw) {
        CHECK(held);
        CHECK(raw == owner.get());
        return owner;
    });
    owner.reset();
    CHECK_FALSE(held);
    CHECK(*ref == 42);
}

TEST_CASE("A blocked world load cannot accumulate workers or publish a superseded request", "[stability]") {
    using namespace std::chrono_literals;
    std::binary_semaphore entered(0), resume(0), done(0);
    std::atomic<bool> cancelled{}, ranObsolete{};
    WorldLoader loader;
    loader.Submit([&](std::stop_token stop) {
        entered.release();
        (void)resume.try_acquire_for(5s);
        cancelled = stop.stop_requested();
    });
    REQUIRE(entered.try_acquire_for(5s));
    for (int i = 0; i < 32; ++i)
        loader.Submit([&](std::stop_token) { ranObsolete = true; });
    loader.Submit([&](std::stop_token stop) { if (!stop.stop_requested()) done.release(); });
    resume.release();
    REQUIRE(done.try_acquire_for(5s));
    loader.Shutdown();
    CHECK(cancelled.load());
    CHECK_FALSE(ranObsolete.load());
    loader.Submit([&](std::stop_token) { done.release(); });
    REQUIRE(done.try_acquire_for(5s));
    loader.Shutdown();
}

TEST_CASE("Queued object finish must never install null over an existing layer", "[stability]") {
    int oldLayer{}, replacement{};
    struct Node { int* objects; } node{&oldLayer};
    struct Task { Node* terrainNode; int* objectLayer; } task{&node, nullptr};
    CHECK_FALSE(guards::CanFinishQueuedObject<Task>(nullptr));
    CHECK_FALSE(guards::CanFinishQueuedObject(&task));
    node.objects = nullptr;
    CHECK_FALSE(guards::CanFinishQueuedObject(&task));
    task.objectLayer = &replacement;
    CHECK(guards::CanFinishQueuedObject(&task));
    node.objects = &oldLayer;
    CHECK(guards::CanFinishQueuedObject(&task));
    task.terrainNode = nullptr;
    CHECK_FALSE(guards::CanFinishQueuedObject(&task));
}

TEST_CASE("A busy GPU query slot stays in flight in the plugin", "[stability]") {
    snan::viewer::RendererConfig config;
    CHECK(config.CanRecord(true));
    config.nonblockingReadback = true;
    CHECK(config.CanRecord(false));
    CHECK_FALSE(config.CanRecord(true));
}

TEST_CASE("A stuck staging copy exhausts one budget across all optional readbacks", "[stability]") {
    struct Context {
        unsigned polls{}, flushes{};
        HRESULT result{DXGI_ERROR_WAS_STILL_DRAWING};
        HRESULT Map(ID3D11Resource*, UINT, D3D11_MAP, UINT flags, D3D11_MAPPED_SUBRESOURCE*) {
            CHECK(flags == D3D11_MAP_FLAG_DO_NOT_WAIT);
            ++polls;
            return result;
        }
        void Flush() { ++flushes; }
    } ctx;
    ReadbackBudget budget;
    D3D11_MAPPED_SUBRESOURCE mapped{};
    std::chrono::steady_clock::time_point time{};
    const auto now = [&] { return time += std::chrono::milliseconds(100); };
    CHECK_FALSE(budget.Map(&ctx, nullptr, mapped, now));
    CHECK(ctx.flushes == 1);
    const auto polls = ctx.polls;
    CHECK(polls == 5);
    CHECK_FALSE(budget.Map(&ctx, nullptr, mapped, now));
    CHECK(ctx.polls == polls);
    ctx.result = S_OK;
    CHECK(ReadbackBudget{}.Map(&ctx, nullptr, mapped, now));
    CHECK(ctx.flushes == 1);
}

TEST_CASE("LOD follows only opted-in parent links and prefers an own cache", "[parentlod]") {
    struct Space {
        unsigned id;
        Space* parentWorld{};
        bool inherits{true};
        unsigned GetFormID() const { return id; }
    };
    Space parent{60}, middle{77, &parent}, city{99, &middle};
    const auto resolve = [&](unsigned own = 0) {
        return LodDataset(&city, [](const auto& w) { return w.inherits ? w.parentWorld : nullptr; },
                          [&](unsigned id) { return id == 60 || id == own; });
    };
    CHECK(resolve() == &parent);
    CHECK(resolve(77) == &middle);
    CHECK(resolve(99) == &city);
    middle.inherits = false;
    CHECK(resolve() == &city);
    middle.inherits = true;
    middle.parentWorld = nullptr;
    CHECK(resolve() == &city);
    middle.parentWorld = &city;
    CHECK(resolve() == &city);
    middle.parentWorld = &middle;
    CHECK(resolve() == &city);
    CHECK_FALSE(UsesMarkarthExterior(99, 60, 0x44, true));
    CHECK(UsesMarkarthExterior(0x16d71, 60, 0x44, true));
    CHECK(UsesMarkarthExterior(0x16d71, 0, 0, true));
    CHECK_FALSE(UsesMarkarthExterior(0x16d71, 0, 0, false));
    CHECK_FALSE(UsesMarkarthExterior(0x16d71, 60, 1, true));
    CHECK_FALSE(UsesMarkarthExterior(0x16d71, 77, 0x44, true));
}

TEST_CASE("Only low warm directional light fades below the distant sun shadow cutoff", "[lighting]") {
    using snan::viewer::HorizonSunlight;
    // Nolvus ENB at the Whiterun vista, plus cool moonlight for comparison.
    const DirectX::XMFLOAT3 dusk{.84741f, .42082f, .07494f}, moon{.22103f, .29931f, .36838f};
    const auto horizon = HorizonSunlight(dusk, 0.f);
    CHECK(horizon.x >= dusk.z);
    CHECK(horizon.x < .2f * dusk.x);
    CHECK(std::abs(horizon.x * dusk.y - horizon.y * dusk.x) < 1.e-6f);
    CHECK(HorizonSunlight(dusk, -.01f).x == horizon.x);
    CHECK(HorizonSunlight(dusk, .04f).x == dusk.x);
    CHECK(HorizonSunlight(dusk, .8f).y == dusk.y);
    CHECK(HorizonSunlight(moon, 0.f).z == moon.z);
    CHECK(HorizonSunlight({1.f, 0.f, 0.f}, 0.f).x == 1.f);
    CHECK(HorizonSunlight({1.f, 1.f, 0.f}, 0.f).x == 1.f);
    CHECK(HorizonSunlight({}, 0.f).x == 0.f);
    float last = horizon.x;
    for (int i = 1; i <= 40; ++i) {
        const float next = HorizonSunlight(dusk, float(i) * .001f).x;
        CHECK(next >= last);
        CHECK(next - last < .03f);
        last = next;
    }
}

TEST_CASE("Generated Whiterun cells do not hide Tamriel's foothills", "[parentlod]") {
    ActiveCellMask city, generated;
    city.Reset(60);
    generated.Reset(60);
    // Fourteen authored WhiterunWorld navigation cells, plus the wall margin.
    for (int y = -3; y <= 0; ++y)
        for (int x = 4; x <= 7; ++x)
            if (!(x == 4 && y == 0) && !(x == 7 && y == -3))
                city.ExcludeGrid(x, y, 3);
    CHECK(city.excludedCount == 34);
    generated.ExcludeGrid(5, -2, 15);
    // The summit and its small rocks share (-2,-11). Only MountainPeak02's
    // conservative bounds reach the generated fringe during TouchesChild.
    CHECK(generated.IsVisible(-2, -11));
    CHECK_FALSE(generated.IsVisible(-2, -9));
    for (auto plugins : {1u, 2u, 7u}) {
        auto mask = generated;
        ResolveWhiterunFootprint(mask, city, 0x1a26f, plugins);
        CHECK(mask.IsVisible(-2, -9));
        CHECK(mask.IsVisible(2, -8));
        CHECK_FALSE(mask.IsVisible(5, -4));
        CHECK_FALSE(mask.IsVisible(6, 0));
        mask.ExcludeGrid(6, 0, 5);
        CHECK_FALSE(mask.IsVisible(8, 2));
        CHECK(mask.excludedCount == 39);
    }
    auto mask = generated;
    ResolveWhiterunFootprint(mask, city, 0x1a26f, 4);
    ResolveWhiterunFootprint(mask, city, 0x16d71, 7);
    ActiveCellMask incomplete;
    incomplete.Reset(60);
    incomplete.ExcludeGrid(6, 0, 3);
    ResolveWhiterunFootprint(mask, incomplete, 0x1a26f, 7);
    CHECK(mask.cellVisibleBitmask == generated.cellVisibleBitmask);
    auto ordinary = city;
    ordinary.ExcludeGrid(4, -5, 3);
    ResolveWhiterunFootprint(ordinary, city, 0x1a26f, 7);
    CHECK_FALSE(ordinary.IsVisible(4, -6));
}

TEST_CASE("A child's footprint survives rolling and partially filled grids", "[parentlod]") {
    ActiveCellMask authored;
    authored.Reset(60);
    authored.Exclude(-13, 24);
    authored.Exclude(-15, 26);
    auto current = authored;
    current.ExcludeGrid(-16, 26, 5);
    CHECK(current.excludedCount == 26);
    CHECK_FALSE(current.IsVisible(-13, 24)); // beyond this grid
    CHECK_FALSE(current.IsVisible(-18, 28)); // empty corner
    CHECK(current.IsVisible(-19, 28));
    current = authored;
    current.ExcludeGrid(-14, 24, 5);
    CHECK(current.excludedCount == 25);
    CHECK(current.IsVisible(-18, 28));
    CHECK_FALSE(current.IsVisible(-15, 26));
    current.Reset(60);
    CHECK(current.IsVisible(-15, 26));
}

TEST_CASE("The season follows the save until the calendar is checked", "[seasons]") {
    const std::string settings = "\xEF\xBB\xBF[Settings]\r\n;5 - seasonal\r\nSeason Type = 5\r\nLast Seed = 3\r\n"
                                 "Hearthfire = 4\r\nFrost Fall = 1\r\nSun's Dusk = 9\r\n[Winter]\r\nLast Seed = 1\r\n";
    constexpr unsigned august = 7, september = 8, october = 9, november = 10, january = 0;
    SeasonTracker t;
    CHECK(t.Current(october) == SeasonTracker::None); // Without the mod there are no seasons.
    t.Settings(settings);
    CHECK(t.Current(august) == SeasonTracker::Summer); // A new game asks the calendar.
    CHECK(t.Current(october) == SeasonTracker::Summer); // Nothing changes while you stay outdoors.
    t.Check(1, october);
    CHECK(t.Current(october) == SeasonTracker::Winter);
    t.Check(2, november);
    CHECK(t.Current(november) == SeasonTracker::None); // An invalid season means none.
    t.Check(3, january);
    CHECK(t.Current(january) == SeasonTracker::Winter); // Missing months keep the mod's defaults.

    const std::string saves = "[Game]\nSave5 = 2\n[Saves]\nSave5_1 = 4|0\nSave6 = 4|1\nSave7 = 1\n";
    const auto load = [&](const char* name) { t.LoadSave(SeasonTracker::Value(saves, "Saves", name)); };
    load("Save5_1");
    CHECK(t.Current(october) == SeasonTracker::Autumn); // The save's season, not October's.
    t.Check(4, october); // The end of that loading screen.
    t.Check(4, october);
    CHECK(t.Current(october) == SeasonTracker::Autumn);
    t.Check(5, october); // The next loading screen.
    CHECK(t.Current(october) == SeasonTracker::Winter);
    load("Save6");
    CHECK(t.Current(august) == SeasonTracker::Winter); // Forced by another mod.
    t.Force(0);
    CHECK(t.Current(august) == SeasonTracker::Autumn);
    load("Save7");
    CHECK(t.Current(august) == SeasonTracker::Winter);
    load("Save5"); // Another section's value does not count. Unknown saves are in summer.
    CHECK(t.Current(october) == SeasonTracker::Summer);
    t.Save(september);
    CHECK(t.Current(september) == SeasonTracker::Autumn);

    t.Settings("[Settings]\nSeason Type = 1\n");
    t.LoadSave("");
    CHECK(t.Current(august) == SeasonTracker::Summer);
    t.Save(august);
    CHECK(t.Current(august) == SeasonTracker::Winter);
    t.Settings("[Settings]\nSeason Type = 0\n");
    CHECK(t.Current(october) == SeasonTracker::None);
    CHECK(SeasonTracker::Folder(SeasonTracker::Autumn) == "aut");
    CHECK(SeasonTracker::Folder(9).empty());
}

TEST_CASE("Our grass stays until the game has placed its own", "[grass-handoff]") {
    GrassHandoff tracker;
    std::vector<GrassHandoff::Cell> cells{{0, 0, true, 5}, {1, 0, false, 0}};
    ActiveCellMask mask;
    auto step = [&](double now, double fade = 0.) {
        mask.Reset(0x3c);
        tracker.Update(now, cells, fade, mask);
    };
    step(0.);
    CHECK(mask.IsVisible(0, 0));
    step(.2);
    CHECK_FALSE(mask.IsVisible(0, 0));
    CHECK(mask.IsVisible(1, 0));
    CHECK(mask.IsVisible(5, 5));
    SECTION("objects first") {
        cells[1].complete = true;
        step(3.);
        CHECK(mask.IsVisible(1, 0));
        cells[1].native = 2;
        step(4.);
        cells[1].native = 6;
        step(4.09);
        step(4.15);
        CHECK(mask.IsVisible(1, 0));
        step(4.3);
        CHECK_FALSE(mask.IsVisible(1, 0));
        REQUIRE(tracker.Events().size() == 1);
        CHECK(tracker.Events()[0].complete == 3.);
        CHECK(tracker.Events()[0].native == 4.09);
    }
    SECTION("grass first") {
        cells[1].native = 3;
        step(1.);
        step(1.2);
        CHECK_FALSE(mask.IsVisible(1, 0));
        cells[1].native = 0; // never brings ours back while the cell is loaded
        step(1.3);
        CHECK_FALSE(mask.IsVisible(1, 0));
        cells.pop_back();
        step(1.4);
        CHECK(mask.IsVisible(1, 0));
    }
    SECTION("waits for the game's fade") {
        cells[1].native = 3;
        step(1., 1.8);
        step(2.5, 1.8);
        CHECK(mask.IsVisible(1, 0));
        step(3., 1.8);
        CHECK_FALSE(mask.IsVisible(1, 0));
    }
    SECTION("bare ground") {
        cells[1].complete = true;
        step(1.);
        step(1. + GrassHandoff::maxWaitSeconds - .1);
        CHECK(mask.IsVisible(1, 0));
        step(1. + GrassHandoff::maxWaitSeconds);
        CHECK_FALSE(mask.IsVisible(1, 0));
    }
}

TEST_CASE("Our grass thins out once the game has its own", "[grass-handoff]") {
    GrassHandoff tracker;
    tracker.fadeOutSeconds = 1.;
    std::vector<GrassHandoff::Cell> cells{{0, 0, true, 5}, {1, 0, true, 0}};
    ActiveCellMask mask;
    auto step = [&](double now) {
        mask.Reset(0x3c);
        tracker.Update(now, cells, 0., mask);
    };
    step(0.);
    CHECK(tracker.Leaving().empty());
    step(1.);
    REQUIRE(tracker.Leaving().size() == 1);
    CHECK(tracker.Leaving()[0].cell == unsigned(ActiveCellMask::BitIndex(0, 0)));
    CHECK(tracker.Leaving()[0].keep == 1.f);
    CHECK(mask.IsVisible(0, 0));
    cells[1].native = 4;
    step(1.4);
    const float first = tracker.Leaving()[0].keep;
    CHECK(first < 1.f);
    step(1.6);
    // Each cell keeps its own clock.
    REQUIRE(tracker.Leaving().size() == 2);
    CHECK(tracker.Leaving()[0].keep < first);
    CHECK(tracker.Leaving()[1].keep == 1.f);
    step(2.1);
    REQUIRE(tracker.Leaving().size() == 1);
    CHECK_FALSE(mask.IsVisible(0, 0));
    CHECK(mask.IsVisible(1, 0));
    step(3.);
    CHECK(tracker.Leaving().empty());
    CHECK_FALSE(mask.IsVisible(1, 0));
}

TEST_CASE("A mixed first grass update does not depend on grid order", "[grass-handoff]") {
    for (bool reverse : {false, true}) {
        GrassHandoff tracker;
        tracker.fadeOutSeconds = 1.;
        ActiveCellMask mask;
        std::array cells{GrassHandoff::Cell{0, 0, true, 0}, GrassHandoff::Cell{1, 0, true, 3}};
        if (reverse) std::swap(cells[0], cells[1]);
        auto step = [&](double now) {
            mask.Reset(0x3c);
            tracker.Update(now, cells, 0., mask);
        };
        step(0.);
        CHECK(tracker.Events().empty());
        CHECK(tracker.Leaving().empty());
        step(.2);
        step(1.3);
        CHECK(mask.IsVisible(0, 0));
        CHECK_FALSE(mask.IsVisible(1, 0));
        step(GrassHandoff::maxWaitSeconds);
        REQUIRE(tracker.Events().size() == 1);
        CHECK(tracker.Events()[0].x == 0);
        step(GrassHandoff::maxWaitSeconds + 1.);
        CHECK_FALSE(mask.IsVisible(0, 0));
    }
}

TEST_CASE("Without native grass ours follows the objects", "[grass-handoff]") {
    GrassHandoff tracker;
    ActiveCellMask mask;
    mask.Reset(0x3c);
    const std::array cells{GrassHandoff::Cell{0, 0, true, 0}, GrassHandoff::Cell{1, 0, false, 0}};
    tracker.Update(0., cells, 0., mask);
    CHECK_FALSE(mask.IsVisible(0, 0));
    CHECK(mask.IsVisible(1, 0));
}

TEST_CASE("DynDOLOD windmill fans hand off only while their replacement is live", "[object-handoff][spin-handoff]") {
    using snan::viewer::MakeSkyrimRefTransform;
    using snan::viewer::SceneInstance;
    // Tamriel Pelagia and Battle-Born. DynDOLOD.esm replaces these temporary
    // REFRs with buried XMarkers. The ESP's new FullLOD refs retain their poses
    // (including Pelagia's .81 scale), with slightly rounded angles.
    constexpr std::uint32_t tamriel = 0x3c, pelagia = 0x96272, battleBorn = 0xc8e6b;
    constexpr std::uint32_t livePelagia = 0xae0e6147, liveBattleBorn = 0xae0e5da9;
    const float p[]{19353.375f, -18577.371f, -3727.9143f}, b[]{33187.56f, -7081.2446f, -3632.9368f};
    const auto pose = [](const float* position, float angle, float scale) {
        const float rotation[]{0.f, 0.f, angle};
        return MakeSkyrimRefTransform(position, rotation, scale);
    };
    SceneInstance fan, other, tower;
    fan.formId = pelagia;
    fan.world = pose(p, 4.35058975f, .81f);
    fan.spin.omega = 1.f;
    other.formId = battleBorn;
    other.world = pose(b, 2.41318703f, 1.f);
    other.spin.omega = -.3f;
    tower.formId = 0x5ca6c;
    tower.world = fan.world; // Even a static sharing the origin must not be matched.
    const std::array cooked{other, fan, tower, fan}; // includes a split animated placement
    const std::array proxies{DynamicLodPlacement{tamriel, liveBattleBorn, pose(b, 2.41318631f, 1.f)},
                             DynamicLodPlacement{tamriel, livePelagia, pose(p, 4.35058928f, .81f)}};
    const auto bound = BindSpins(tamriel, cooked, proxies).replacements;
    REQUIRE(bound.size() == 2);
    CHECK(bound[0].cooked == pelagia);
    CHECK(bound[0].live == livePelagia);
    CHECK(bound[1].cooked == battleBorn);
    CHECK(bound[1].live == liveBattleBorn);

    SpinHandoff handoff;
    const std::array native{tower.formId, 0xf0000u};
    const auto one = handoff.Hidden(native, bound, [](auto id) { return id == livePelagia; });
    CHECK(std::ranges::equal(one, std::array{tower.formId, pelagia, 0xf0000u}));
    // A city using the parent dataset has no ordinary live-reference scan.
    const auto both = handoff.Hidden({}, bound, [](auto) { return true; });
    CHECK(std::ranges::equal(both, std::array{pelagia, battleBorn}));
    const auto distant = handoff.Hidden(native, bound, [](auto) { return false; });
    CHECK(std::ranges::equal(distant, native));
    CHECK(handoff.Hidden({}, bound, [](auto) { return false; }).empty());
    const std::array alreadyHidden{pelagia, battleBorn};
    CHECK(std::ranges::equal(handoff.Hidden(alreadyHidden, bound, [](auto) { return true; }), alreadyHidden));

    CHECK(BindSpins(0x1a26f, cooked, proxies).replacements.empty());
    const auto vanilla = BindSpins(tamriel, cooked, {});
    CHECK(vanilla.replacements.empty());
    CHECK(vanilla.Spinning(pelagia));
    CHECK(vanilla.Spinning(battleBorn));
    CHECK_FALSE(vanilla.Spinning(tower.formId));
    CHECK(vanilla.originals.size() == 2);
    auto regenerated = proxies;
    regenerated[0].form = 0xac0c957d;
    regenerated[1].form = 0xac0c98ea;
    const auto rebound = BindSpins(tamriel, cooked, regenerated).replacements;
    REQUIRE(rebound.size() == 2);
    CHECK(rebound[0].live == regenerated[1].form);
    CHECK(rebound[1].live == regenerated[0].form);
    auto unrelated = proxies;
    unrelated[0].transform._43 += 1.f;
    unrelated[1].transform = pose(p, 4.f, .81f);
    CHECK(BindSpins(tamriel, cooked, unrelated).replacements.empty());
    auto ambiguous = cooked;
    ambiguous[3].formId = 0x1234;
    CHECK(BindSpins(tamriel, ambiguous, proxies).replacements.size() == 1);
}

TEST_CASE("Object handoff follows each eligible REFR including split geometry", "[object-handoff]") {
    using State = ObjectHandoff::State;
    using Piece = ObjectHandoff::Piece;
    ObjectHandoff tracker;
    ActiveCellMask cells;
    cells.Reset(0x3c);
    cells.Exclude(0, 0);
    constexpr unsigned cell = 128 * 256 + 127;
    const std::array rows{Piece{cell, 11, 3}, Piece{cell, 11, 33}, Piece{cell, 12, 7}, Piece{cell, 13, 8}};
    auto candidates = [&](unsigned key) {
        CHECK(key == cell);
        return std::span(rows);
    };
    auto late = State::Waiting;
    auto probe = [&](unsigned form, unsigned key) {
        CHECK(key == cell);
        return form == 11 ? late : form == 12 ? State::Ready : State::Ignore;
    };
    const std::array partial{cell};
    CHECK(tracker.Update(1, 0., cells, {}, candidates, probe).probes == 0);
    const auto early = tracker.Update(2, .02, cells, partial, candidates, probe);
    CHECK(early.probes == 3);
    CHECK(early.early == 1);
    REQUIRE(tracker.Exceptions().size() == 1);
    CHECK(tracker.Exceptions()[0].form == 12);
    cells.Exclude(-1, 0);
    const auto joined = tracker.Update(3, .04, cells, {}, candidates, probe);
    CHECK(joined.joined == 1);
    CHECK(joined.probes == 3);
    CHECK(joined.held == 1);
    REQUIRE(tracker.Exceptions().size() == 2);
    CHECK(tracker.Exceptions()[0].instance == 3);
    CHECK(tracker.Exceptions()[1].instance == 33);
    CHECK(tracker.Update(4, .07, cells, {}, candidates, probe).probes == 1);
    late = State::Ready;
    CHECK(tracker.Update(5, .10, cells, {}, candidates, probe).released == 1);
    CHECK(tracker.Exceptions().empty());
    late = State::Waiting;
    CHECK(tracker.Update(6, .12, cells, {}, candidates, probe).probes == 0);
    CHECK(tracker.Exceptions().empty());
}

TEST_CASE("Ready objects blend out together before the game's copy stands alone", "[object-handoff]") {
    using State = ObjectHandoff::State;
    using Piece = ObjectHandoff::Piece;
    ObjectHandoff tracker;
    tracker.dissolveSeconds = .6;
    ActiveCellMask cells;
    cells.Reset(0x3c);
    cells.Exclude(0, 0);
    constexpr unsigned cell = 128 * 256 + 129;
    const std::array rows{Piece{cell, 11, 3}, Piece{cell, 12, 7}, Piece{cell, 13, 8}};
    std::array states{State::Fading, State::Fading, State::Ready};
    const std::array partial{cell};
    const std::array<std::uint32_t, 1> native{13};
    unsigned frame = 0;
    bool joined = false;
    auto run = [&](double now) {
        return tracker.Update(++frame, now, cells, joined ? std::span<const unsigned>{} : std::span<const unsigned>(partial),
                              [&](unsigned) { return std::span(rows); }, [&](unsigned form, unsigned) { return states[form - 11]; }, native);
    };
    run(0.);
    run(.01);
    // Already on screen as a large reference: ours was hidden, so there is nothing to blend.
    REQUIRE(tracker.Exceptions().size() == 1);
    CHECK(tracker.Exceptions()[0].form == 13);
    states[0] = states[1] = State::Ready;
    double now = .02;
    float last = 1.f;
    unsigned blended = 0;
    for (; now < 1.2; now += .02) {
        if (now > .5 && !joined) {
            cells.Exclude(1, 0); // The cell completes in the middle of the fade.
            joined = true;
        }
        run(now);
        if (tracker.Dissolving().empty()) continue;
        CHECK(tracker.Dissolving().size() == 2);
        CHECK(tracker.DissolveWeight() <= last);
        CHECK(last - tracker.DissolveWeight() < .06f);
        last = tracker.DissolveWeight();
        ++blended;
        // Ours must stay visible: no exception while the cell is ours, one each once it is the game's.
        const auto ours = std::ranges::count_if(tracker.Exceptions(), [](auto& p) { return p.form != 13; });
        CHECK(ours == (joined ? 2 : 0));
    }
    CHECK(blended >= 28);
    CHECK(last < .01f);
    CHECK(tracker.Exceptions().empty());
    CHECK(tracker.Dissolving().empty());
    for (int i = 0; i < 5; ++i) run(now += .02);
    CHECK(tracker.Exceptions().empty());
}

TEST_CASE("Nothing blends out twice after a break", "[object-handoff]") {
    ObjectHandoff tracker;
    tracker.dissolveSeconds = .6;
    ActiveCellMask cells;
    cells.Reset(0x3c);
    cells.Exclude(0, 0);
    const std::array partial{128u * 256u + 129u};
    const std::array rows{ObjectHandoff::Piece{partial[0], 7, 55}};
    auto run = [&](unsigned frame, double now) {
        tracker.Update(frame, now, cells, partial, [&](auto) { return std::span(rows); },
                       [](auto, auto) { return ObjectHandoff::State::Ready; });
    };
    run(1, 0.);
    for (unsigned i = 2; i < 6; ++i) {
        run(i, i * .02);
        CHECK(tracker.Exceptions().size() == 1);
        CHECK(tracker.Dissolving().empty());
    }
}

TEST_CASE("Object probes have a per-frame budget and never split a reference", "[object-handoff]") {
    using State = ObjectHandoff::State;
    ObjectHandoff tracker;
    ActiveCellMask cells;
    cells.Reset(0x3c);
    cells.Exclude(0, 0);
    constexpr unsigned cell = 128 * 256 + 129;
    constexpr auto limit = ObjectHandoff::maxProbes;
    std::vector<ObjectHandoff::Piece> rows;
    for (unsigned i = 0; i <= limit; ++i) {
        rows.push_back({cell, i + 1, 2 * i});
        rows.push_back({cell, i + 1, 2 * i + 1});
    }
    unsigned calls = 0;
    auto candidates = [&](unsigned) { return std::span(rows); };
    auto probe = [&](unsigned, unsigned) { ++calls; return State::Waiting; };
    tracker.Update(1, .01, cells, {}, candidates, probe);
    cells.Exclude(1, 0);
    const auto started = tracker.Update(2, .02, cells, {}, candidates, probe);
    CHECK(started.held == limit);
    CHECK(started.skipped == 2);
    CHECK(calls == limit);
    REQUIRE(tracker.Exceptions().size() == 2 * limit);
    CHECK(tracker.Exceptions().back().instance == 2 * limit - 1);
    tracker.Update(2, .02, cells, {}, candidates, probe);
    CHECK(calls == limit);
    CHECK(tracker.Exceptions().size() == 2 * limit);
    CHECK(tracker.Update(3, .03, cells, {}, candidates, probe).probes == limit);
    CHECK(calls == 2 * limit);
    CHECK(tracker.Exceptions().size() == 2 * limit);
}

TEST_CASE("Object handoff follows diagonal steps of a large loaded grid", "[object-handoff]") {
    using State = ObjectHandoff::State;
    using Piece = ObjectHandoff::Piece;
    const auto grid = [](int size, int x, int y) {
        ActiveCellMask cells;
        cells.Reset(0x3c, 0, 0, unsigned(size));
        cells.ExcludeGrid(x, y, unsigned(size));
        return cells;
    };
    // As many objects in each new cell as a cell of the default grid may have.
    constexpr unsigned perCell = ObjectHandoff::maxProbes / 9;
    std::vector<Piece> rows;
    const auto candidates = [&](std::uint32_t cell) {
        rows.clear();
        for (unsigned i = 0; i < perCell; ++i) rows.push_back({cell, cell * perCell + i + 1, i});
        return std::span<const Piece>(rows);
    };
    const auto waiting = [](auto, auto) { return State::Waiting; };
    for (const int size : {5, 7, 9, 11}) {
        CAPTURE(size);
        const unsigned edge = unsigned(2 * size - 1);
        ObjectHandoff tracker;
        tracker.Update(1, .01, grid(size, 0, 0), {}, candidates, waiting);
        const auto step = tracker.Update(2, .02, grid(size, 1, 1), {}, candidates, waiting);
        CHECK(step.joined == edge);
        CHECK(step.held == edge * perCell);
        CHECK(step.skipped == 0);
        CHECK(tracker.Update(3, .03, grid(size, 2, 1), {}, candidates, waiting).joined == unsigned(size));
        // Travel to another place still starts over.
        CHECK(tracker.Update(4, .04, grid(size, 40, 0), {}, candidates, waiting).probes == 0);
        CHECK(tracker.Exceptions().empty());
        tracker.Update(5, .05, grid(size, 40, 0), {}, candidates, waiting);
        CHECK(tracker.Update(6, .06, grid(size, 43, 3), {}, candidates, waiting).joined == 0);
    }
    // The default grid keeps its limits.
    CHECK(ObjectHandoff::ProbeBudget(grid(5, 0, 0)) == ObjectHandoff::maxProbes);
    CHECK(ObjectHandoff::ProbeBudget(ActiveCellMask{}) == ObjectHandoff::maxProbes);
    CHECK(2 * ObjectHandoff::EdgeCells(ActiveCellMask{}) == 18);
}

TEST_CASE("Only the game's own distant objects count as LOD draws", "[object-handoff][lod-filter]") {
    struct Node {
        const Node* parent{};
        bool reference{};
    };
    const Node scene, objects{&scene}, trees{&scene}, land{&scene}, cellNode{&scene};
    const auto kind = [&](const Node& shape, bool lodMaterial) {
        return ClassifyLodDraw(&shape, lodMaterial, &objects, &trees, &land, [](const Node& n) { return n.reference; });
    };
    // A full model with a LOD material, as the aqueduct of Northern Scenery. The owner is on its root.
    const Node model{&cellNode, true}, part{&model}, shape{&part};
    CHECK(kind(shape, true) == LodDraw::None);
    CHECK(kind(shape, false) == LodDraw::None);
    CHECK(kind(Node{&cellNode, true}, true) == LodDraw::None); // A model of one shape

    const Node block{&objects}, lodShape{&block}, treeBlock{&trees}, treeShape{&treeBlock}, landBlock{&land}, landShape{&landBlock};
    for (const bool lodMaterial : {false, true}) {
        CAPTURE(lodMaterial);
        CHECK(kind(lodShape, lodMaterial) == LodDraw::Objects);
        CHECK(kind(treeShape, lodMaterial) == (lodMaterial ? LodDraw::Objects : LodDraw::Trees));
        CHECK(kind(landShape, lodMaterial) == (lodMaterial ? LodDraw::Objects : LodDraw::None));
    }
    // Not attached anywhere yet: only the material can tell.
    const Node loose;
    CHECK(kind(loose, true) == LodDraw::Objects);
    CHECK(kind(loose, false) == LodDraw::None);
    CHECK(ClassifyLodDraw<Node>(nullptr, true, nullptr, nullptr, nullptr, [](const Node&) { return true; }) == LodDraw::Objects);
    CHECK(ClassifyLodDraw<Node>(&shape, true, nullptr, nullptr, nullptr, [](const Node& n) { return n.reference; }) == LodDraw::None);
    // Deep models still find their owner.
    std::vector<Node> chain(60);
    chain[0] = {&model};
    for (std::size_t i = 1; i < chain.size(); ++i) chain[i] = {&chain[i - 1]};
    CHECK(kind(chain.back(), true) == LodDraw::None);
}

TEST_CASE("Object holds end on cancellation, timeout or discontinuity", "[object-handoff]") {
    using State = ObjectHandoff::State;
    ObjectHandoff tracker;
    ActiveCellMask cells;
    cells.Reset(0x3c);
    cells.Exclude(0, 0);
    const auto before = cells;
    const std::array rows{ObjectHandoff::Piece{128 * 256 + 129, 7, 55}};
    State state = State::Waiting;
    auto step = [&](unsigned frame, double now) {
        return tracker.Update(frame, now, cells, {}, [&](auto) { return std::span(rows); },
                              [&](auto, auto) { return state; });
    };
    step(1, 0.);
    cells.Exclude(1, 0);
    REQUIRE(step(2, .01).held == 1);
    SECTION("no second hold after timeout") {
        CHECK(step(3, .40).held == 1);
        CHECK(step(4, .80).held == 1);
        CHECK(step(5, 1.02).expired == 1);
        CHECK(step(6, 1.04).probes == 0);
    }
    SECTION("a fade that is not finished never leaves a gap") {
        state = State::Fading;
        CHECK(step(3, .40).held == 1);
        unsigned probes = 0;
        for (unsigned i = 4; i < 84; ++i) {
            const auto s = step(i, .40 + i * .1);
            CHECK(s.held == 1);
            CHECK(s.expired == 0);
            probes += s.probes;
        }
        CHECK(probes == 80 / ObjectHandoff::fadeProbeFrames);
        state = State::Ready;
        unsigned released = 0;
        for (unsigned i = 84; i < 92; ++i) released += step(i, .40 + i * .1).released;
        CHECK(released == 1);
        CHECK(tracker.Exceptions().empty());
    }
    SECTION("a held object is not hidden either, until the game's own is there") {
        const std::array<std::uint32_t, 3> hidden{3, 7, 9};
        state = State::Fading;
        for (unsigned i = 3; i < 20; ++i) {
            CHECK(step(i, i * .02).held == 1);
            CHECK(std::ranges::equal(tracker.WithoutHeld(hidden), std::array{3u, 9u}));
        }
        state = State::Ready;
        for (unsigned i = 20; i < 28; ++i) step(i, i * .02);
        CHECK(std::ranges::equal(tracker.WithoutHeld(hidden), hidden));
    }
    SECTION("disabled or removed") {
        state = State::Ignore;
        CHECK(step(3, .10).held == 0);
    }
    SECTION("reverse across boundary") {
        cells = before;
        CHECK(step(3, .10).probes == 0);
    }
    SECTION("world change") {
        cells.worldspaceFormId = 0x04000800;
        CHECK(step(3, .10).probes == 0);
    }
    SECTION("skipped main pass") { CHECK(step(4, .1).probes == 0); }
    SECTION("long stall") { CHECK(step(3, 2.).probes == 0); }
    SECTION("camera cut across multiple cells") {
        for (int i = 1; i <= 20; ++i) cells.Exclude(i, 1);
        CHECK(step(3, .02).probes == 0);
    }
    SECTION("feature switched off") {
        tracker.Reset();
        CHECK(step(3, .10).probes == 0);
    }
    CHECK(tracker.Exceptions().empty());
}

TEST_CASE("A large reference that fades in again is covered from the first frame of its fade", "[object-handoff]") {
    using State = ObjectHandoff::State;
    ObjectHandoff tracker;
    ActiveCellMask cells;
    cells.Reset(0x3c);
    cells.Exclude(0, 0);
    constexpr unsigned cell = 128 * 256 + 129;
    const std::array rows{ObjectHandoff::Piece{cell, 7, 55}, ObjectHandoff::Piece{cell, 8, 56}};
    const std::array<std::uint32_t, 2> native{3, 7};
    const std::array partial{cell};
    State state = State::Ready;
    auto step = [&](unsigned frame, double now, std::span<const unsigned> loading = {}) {
        return tracker.Update(frame, now, cells, loading, [&](auto) { return std::span(rows); },
                              [&](auto form, auto) { return form == 7 ? state : State::Ready; }, native);
    };
    auto hidden = [&] { return std::ranges::equal(tracker.WithoutHeld(native), native); };
    step(1, 0.);
    SECTION("the fade starts some frames after the cell joins") {
        cells.Exclude(1, 0);
        CHECK(step(2, .02).held == 0);
        CHECK(step(3, .04).probes == 1);
        CHECK(tracker.Exceptions().empty());
        CHECK(hidden());
        state = State::Fading;
        CHECK(step(4, .06).held == 1);
        REQUIRE(tracker.Exceptions().size() == 1);
        CHECK(tracker.Exceptions()[0].form == 7);
        CHECK_FALSE(hidden());
        for (unsigned i = 5; i < 100; ++i) CHECK(step(i, i * .02).held == 1);
        state = State::Ready;
        for (unsigned i = 100; i < 108; ++i) step(i, i * .02);
        CHECK(tracker.Exceptions().empty());
        CHECK(hidden());
    }
    SECTION("no fade, so it is left alone after a moment") {
        cells.Exclude(1, 0);
        for (unsigned i = 2; i < 40; ++i) CHECK(step(i, i * .02).held == 0);
        CHECK(step(40, .8).probes == 0);
        state = State::Fading;
        CHECK(step(41, .82).probes == 0);
        CHECK(hidden());
    }
    SECTION("the fade starts while its cell is still loading") {
        state = State::Fading;
        CHECK(step(2, .02, partial).early == 1);
        REQUIRE(tracker.Exceptions().size() == 1);
        CHECK(tracker.Exceptions()[0].form == 8);
        CHECK_FALSE(hidden());
        state = State::Ready;
        CHECK(step(3, .04, partial).early == 2);
        CHECK(hidden());
    }
}

TEST_CASE("Photo commands stay on the current main pass and reset on loss of the exterior", "[photo][controls]") {
    using namespace snan::skse::photo;
    Session session;
    Config cfg;
    auto step = [&](Command op, bool active = true, unsigned batches = 32, std::uint64_t ms = 2000) {
        return session.Advance(op, cfg, active, batches, ms);
    };
    CHECK(step(Command::ToggleGeometry, false) != nullptr);
    CHECK_FALSE(session.state.full);
    step(Command::ToggleNeedles, false);
    CHECK_FALSE(session.state.finer);
    step(Command::ToggleGeometry, true, 0);
    CHECK_FALSE(session.state.available);
    cfg.distantRenderScale = .5f;
    step(Command::ToggleGeometry);
    CHECK_FALSE(session.state.full);
    cfg.distantRenderScale = 1;
    step(Command::ToggleGeometry);
    CHECK(session.state.full);
    REQUIRE(step(Command::None, false) != nullptr);
    CHECK_FALSE(session.state.full);
    CHECK(std::string_view(session.state.message) == "Full geometry off");
    step(Command::ToggleGeometry);
    CHECK(session.state.message[0] == 0);
    step(Command::ToggleNeedles);
    CHECK(session.state.full);
    CHECK(session.state.finer);
    step(Command::ToggleGeometry);
    CHECK_FALSE(session.state.full);
    CHECK(session.state.finer);
    step(Command::ToggleGeometry);
    REQUIRE(step(Command::Capture) == nullptr);
    REQUIRE(session.state.busy);
    auto* record = session.BeginCapture();
    REQUIRE(record);
    CHECK_FALSE(session.BeginCapture());
    record->Set(true, "test");
    REQUIRE(step(Command::None) != nullptr);
    CHECK(session.state.saved == 1);
    CHECK_FALSE(session.state.busy);
    CHECK(step(Command::Capture) != nullptr); // rate limit
    CHECK_FALSE(session.BeginCapture());
    step(Command::Capture, true, 12, 4000);
    CHECK(session.state.busy);
    CHECK(step(Command::None, false) != nullptr); // missing callback
    CHECK_FALSE(session.BeginCapture());
    CHECK_FALSE(session.state.full);
    CHECK(session.state.saved == 1);
    cfg.benchmarkRun = 42;
    step(Command::ToggleGeometry);
    CHECK(session.state.locked);
    CHECK_FALSE(session.state.full);
    CHECK_FALSE(session.state.finer);
    cfg.benchmarkRun = 0;
    cfg.enabled = false;
    step(Command::Capture);
    CHECK_FALSE(session.BeginCapture());
    CHECK_FALSE(session.state.active);
    Publish(session.state);
    CHECK(Read().saved == 1);
    Request(Command::ToggleGeometry);
    Request(Command::Capture);
    CHECK(Consume().command == Command::ToggleGeometry);
    CHECK(Consume().command == Command::None);
    Publish({});
}

TEST_CASE("Photo handoff grows from Nanite everywhere to the full loaded grid", "[photo][controls]") {
    using namespace snan::skse::photo;
    CHECK(NormalizeGridLength(0) == 5);
    CHECK(NormalizeGridLength(256) == 255);
    CHECK(NormalizeGridLength(UINT32_MAX) == 255);
    CHECK(HandoffMaxStep(0) == 3);
    CHECK(HandoffKeepGrid(1, 0) == 3);
    for (int length = 1; length <= 255; ++length) {
        CAPTURE(length);
        const auto grid = static_cast<std::uint8_t>(length);
        REQUIRE(NormalizeGridLength(grid) == grid);
        const int maxStep = HandoffMaxStep(grid);
        REQUIRE(maxStep == length / 2 + 1);
        CHECK(HandoffKeepGrid(255, grid) == 0);
        char label[48];
        FormatHandoffLabel(0, grid, label, sizeof(label));
        CHECK(std::string_view(label) == std::format("Normal ({}x{} native)", length, length));
        CHECK(HandoffKeepGrid(0, grid) == grid);
        CHECK_FALSE(OverrideCell(0, grid, length, -length));
        const float range = static_cast<float>(length) * 4096.f;
        CHECK_FALSE(OverridePersistentRef(0, range, -range, 0, 0, grid));

        // Count native squares in slider order, independently of how the hook removes rings.
        for (int pos = 0; pos < maxStep; ++pos) {
            CAPTURE(pos);
            const auto mode = static_cast<std::uint8_t>(maxStep - pos);
            const int keep = pos ? 2 * pos - 1 : 0;
            CHECK(HandoffKeepGrid(mode, grid) == keep);
            FormatHandoffLabel(mode, grid, label, sizeof(label));
            if (pos)
                CHECK(std::string_view(label) == std::format("{}x{} native / outer Nanite", keep, keep));
            else
                CHECK(std::string_view(label) == "0x0 (Nanite everywhere)");

            const float edge = static_cast<float>(pos) * 4096.f;
            if (pos) {
                CHECK_FALSE(OverrideCell(mode, grid, 1 - pos, pos - 1));
                CHECK_FALSE(OverridePersistentRef(mode, edge - 1.f, 0.f, 0, 0, grid));
            }
            CHECK(OverrideCell(mode, grid, 0, -pos));
            CHECK(OverridePersistentRef(mode, edge, 0.f, 0, 0, grid));
            CHECK(OverridePersistentRef(mode, range, -range, 0, 0, grid));
            CHECK_FALSE(OverridePersistentRef(mode, range, -range - 1.f, 0, 0, grid));
        }
    }
}

TEST_CASE("Photo freeze is opt-in and skips inactive, diagnostic and benchmark loads", "[photo][controls]") {
    Config cfg;
    CHECK_FALSE(photo::FreezeOnLoad(cfg));
    cfg.freezeHandoffOnLoad = true;
    CHECK(photo::FreezeOnLoad(cfg));
    cfg.enabled = false;
    CHECK_FALSE(photo::FreezeOnLoad(cfg));
    cfg.enabled = true;
    cfg.benchmarkRun = 1;
    CHECK_FALSE(photo::FreezeOnLoad(cfg));
    cfg.benchmarkRun = 0;
    cfg.debugMode = 1;
    CHECK_FALSE(photo::FreezeOnLoad(cfg));
    cfg.debugMode = 0;
    cfg.captureImageStages = ImageTraceMode::Reference;
    CHECK_FALSE(photo::FreezeOnLoad(cfg));
}

TEST_CASE("Photo handoff suppresses only normal and main depth passes through the shadow mask", "[photo][controls]") {
    CHECK(photo::ShouldSuppressHandoffRenderMode(0x00u));
    for (std::uint32_t mode = 0x01u; mode <= 0x0Bu; ++mode) {
        CAPTURE(mode);
        CHECK(photo::ShouldSuppressHandoffRenderMode(mode));
    }
    CHECK(photo::ShouldSuppressHandoffRenderMode(0x0Cu));
    for (std::uint32_t mode = 0x0Du; mode <= 0x1Cu; ++mode) {
        CAPTURE(mode);
        CHECK_FALSE(photo::ShouldSuppressHandoffRenderMode(mode));
    }
    CHECK_FALSE(photo::ShouldSuppressHandoffRenderMode(0xFFFFFFFFu));
}

TEST_CASE("Photo handoff keeps concentric native squares within a loaded grid", "[photo][controls]") {
    constexpr std::array nativeCounts{25u, 9u, 1u, 0u};
    constexpr int cx = -7, cy = 12;
    for (std::uint8_t mode = 0; mode < nativeCounts.size(); ++mode) {
        CAPTURE(mode);
        ActiveCellMask real, objects;
        for (int x = cx - 2; x <= cx + 2; ++x) {
            for (int y = cy - 2; y <= cy + 2; ++y) {
                real.Exclude(x, y);
                if (!photo::OverrideCell(mode, 5, x - cx, y - cy)) objects.Exclude(x, y);
                const bool outer = x == cx - 2 || x == cx + 2 || y == cy - 2 || y == cy + 2;
                const bool center = x == cx && y == cy;
                CHECK(objects.IsVisible(x, y) == (mode == 3 || (mode == 2 && !center) || (mode == 1 && outer)));
                CHECK_FALSE(real.IsVisible(x, y));
            }
        }
        CHECK(real.excludedCount == 25);
        CHECK(objects.excludedCount == nativeCounts[mode]);
    }
}

TEST_CASE("Photo handoff keeps the player native while the loaded grid lags", "[photo][controls][object-handoff]") {
    const photo::Cell loaded{6, -5}, player{7, -5};
    const auto center = photo::HandoffCenter(2, 5, loaded, 30208.f, -16400.f);
    REQUIRE(center == player);
    CHECK_FALSE(photo::OverrideCell(2, 5, player.first - center->first, player.second - center->second));
    CHECK(photo::OverrideCell(2, 5, loaded.first - center->first, loaded.second - center->second));
    CHECK(photo::HandoffCenter(3, 5, loaded, 30208.f, -16400.f) == loaded); // explicit 0x0
    // The 3x3 square must fit the 5x5 even when the player is on its very edge.
    CHECK(photo::HandoffCenter(1, 5, loaded, 8.f * 4096, -16400.f) == player);
    CHECK_FALSE(photo::HandoffCenter(2, 5, loaded, 9.f * 4096, -16400.f));
    CHECK_FALSE(photo::HandoffCenter(2, 5, loaded, std::numeric_limits<float>::quiet_NaN(), 0.f));
    CHECK_FALSE(photo::HandoffCenter(0, 5, loaded, 30208.f, -16400.f));

    ActiveCellMask real, objects;
    real.Reset(0x3c);
    objects.Reset(0x3c);
    real.Exclude(7, -5);
    objects.Exclude(7, -5);
    real.Exclude(6, -5);
    CHECK_FALSE(photo::SwitchedCell(30208.f, -16400.f, real, objects));
    CHECK(photo::SwitchedCell(6.f * 4096, -16400.f, real, objects) == loaded);
    CHECK_FALSE(photo::SwitchedCell(6.f * 4096, -16384.f, real, objects)); // partial or unloaded
    CHECK_FALSE(photo::SwitchedCell(128.f * 4096, -16400.f, real, objects));
    CHECK_FALSE(photo::SwitchedCell(0.f, std::numeric_limits<float>::infinity(), real, objects));
    objects.Reset(0x04000800);
    CHECK_FALSE(photo::SwitchedCell(6.f * 4096, -16400.f, real, objects));
}

TEST_CASE("Persistent handoff uses world position and stays within the grid search range", "[photo][controls]") {
    using photo::OverridePersistentRef;
    // The native 1x1 square is cell (-1, 1), including its lower edges.
    CHECK_FALSE(OverridePersistentRef(2, -1.f, 4096.f, -1, 1, 5));
    CHECK_FALSE(OverridePersistentRef(2, -4096.f, 8191.f, -1, 1, 5));
    CHECK(OverridePersistentRef(2, -4097.f, 4096.f, -1, 1, 5));
    CHECK(OverridePersistentRef(2, 0.f, 4095.f, -1, 1, 5));
    CHECK_FALSE(OverridePersistentRef(1, 0.f, 4095.f, -1, 1, 5));
    CHECK(OverridePersistentRef(1, 4096.f, 4095.f, -1, 1, 5));
    CHECK_FALSE(OverridePersistentRef(0, 4096.f, 4095.f, -1, 1, 5));
    CHECK(OverridePersistentRef(3, 0.f, 0.f, 0, 0, 5));
    CHECK(OverridePersistentRef(3, 5 * 4096.f, -5 * 4096.f, 0, 0, 5));
    CHECK_FALSE(OverridePersistentRef(3, 6 * 4096.f, 0.f, 0, 0, 5));
    CHECK_FALSE(OverridePersistentRef(3, 0.f, -5 * 4096.f - 1.f, 0, 0, 5));
    CHECK_FALSE(OverridePersistentRef(3, 4096.f, 0.f, 0, 0, 0));
    CHECK_FALSE(OverridePersistentRef(3, 0.f, 0.f, 0, 0, -1));
    CHECK(OverridePersistentRef(128, 256 * 4096.f, 0.f, 0, 0, 256));
    for (float invalid : {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(),
                          std::numeric_limits<float>::max()}) {
        CHECK_FALSE(OverridePersistentRef(3, invalid, 0.f, 0, 0, 5));
        CHECK_FALSE(OverridePersistentRef(3, 0.f, invalid, 0, 0, 5));
    }
}

TEST_CASE("Photo handoff hotkey defaults to one native cell and clamps on grid changes", "[photo][controls]") {
    using namespace snan::skse::photo;
    Config cfg;
    for (int length = 1; length <= 255; ++length) {
        CAPTURE(length);
        Session s;
        const auto grid = static_cast<std::uint8_t>(length);
        auto advance = [&](Requests requests) { return s.Advance(requests, cfg, true, 0, 1000, {}, true, grid); };
        REQUIRE(advance(Command::ToggleHandoff) == s.state.message);
        CHECK(s.state.loadedGridLength == grid);
        const int defaultMode = length == 1 ? 1 : length / 2;
        CHECK(s.state.handoffMode == defaultMode);
        CHECK(std::string_view(s.state.message) ==
              (length == 1 ? "0x0 (Nanite everywhere)" : "1x1 native / outer Nanite"));
        REQUIRE(advance(Command::ToggleHandoff) == s.state.message);
        CHECK(s.state.handoffMode == 0);
        CHECK(std::string_view(s.state.message) == std::format("Normal ({}x{} native)", length, length));
        Requests slider;
        slider.handoffMode = 256;
        advance(slider);
        CHECK(s.state.handoffMode == HandoffMaxStep(grid));
        slider.handoffMode = -1;
        advance(slider);
        CHECK(s.state.handoffMode == 0);
        advance(Command::ToggleHandoff);
        CHECK(s.state.handoffMode == HandoffMaxStep(grid));
        CHECK(std::string_view(s.state.message) == "0x0 (Nanite everywhere)");
        s.ResetHandoff();
        CHECK(s.state.handoffMode == 0);
        CHECK(s.lastActiveHandoffMode == defaultMode);
    }

    Session s;
    auto step = [&](std::uint8_t grid, Requests requests = {}) {
        s.Advance(requests, cfg, true, 0, 1000, {}, true, grid);
    };
    step(0);
    CHECK(s.state.loadedGridLength == 5);
    Requests slider;
    slider.handoffMode = 9;
    step(25, slider);
    step(15); // No slider event on the frame that shrinks the grid.
    CHECK(s.state.handoffMode == 8);
    step(15, Command::ToggleHandoff);
    CHECK(s.state.handoffMode == 0);
    step(7, Command::ToggleHandoff);
    CHECK(s.state.handoffMode == 4);
    CHECK(s.lastActiveHandoffMode == 4);
    step(15);
    CHECK(s.state.handoffMode == 4);
    step(15, Command::ToggleHandoff);
    step(15, Command::ToggleHandoff);
    CHECK(std::string_view(s.state.message) == "7x7 native / outer Nanite");
}

TEST_CASE("Photo comparison sliders coalesce independently and the hotkey remembers the override", "[photo][controls]") {
    using namespace snan::skse::photo;
    Session s;
    Config cfg;
    auto advance = [&](bool active = true) { s.Advance(Consume(), cfg, active, 0, 1000); };
    CHECK(s.state.handoffMode == 0);
    Request(Command::ToggleHandoff);
    advance();
    CHECK(s.state.handoffMode == 2);
    SetHandoffMode(1);
    SetNativeDetailBoost(32);
    SetNativeDetailBoost(64);
    Request(Command::ToggleNeedles);
    advance();
    CHECK(s.state.finer);
    CHECK(s.state.handoffMode == 1);
    CHECK(s.state.nativeDetailBoost == 64);
    Request(Command::ToggleHandoff);
    advance();
    CHECK(s.state.handoffMode == 0);
    CHECK(s.state.nativeDetailBoost == 64);
    Request(Command::ToggleHandoff);
    advance();
    CHECK(s.state.handoffMode == 1);
    SetHandoffMode(4);
    SetNativeDetailBoost(101);
    advance();
    CHECK(s.state.handoffMode == 3);
    CHECK(s.state.nativeDetailBoost == 100);
    SetHandoffMode(0);
    advance();
    Request(Command::ToggleHandoff);
    advance();
    CHECK(s.state.handoffMode == 3);
    CHECK_FALSE(s.state.busy);

    SECTION("renderer disabled preserves native boost while resetting handoff") {
        cfg.enabled = false;
        s.Advance(Consume(), cfg, false, 0, 1000, {}, /*exterior=*/true);
        CHECK(s.state.handoffMode == 0);
        CHECK(s.state.nativeDetailBoost == 100);
        CHECK(s.lastActiveHandoffMode == 2);
        return;
    }
    SECTION("diagnostics lock") { cfg.debugMode = 1; advance(); }
    SECTION("left exterior") { s.Advance(Consume(), cfg, false, 0, 1000, {}, /*exterior=*/false); }
    SECTION("explicit reset") { s.Reset(); }
    CHECK(s.state.handoffMode == 0);
    CHECK(s.state.nativeDetailBoost == 0);
    CHECK(s.lastActiveHandoffMode == 2);
}

TEST_CASE("Native detail boost captures once, never lowers higher values and restores exactly", "[photo][controls]") {
    using namespace snan::skse::photo;
    struct Setting {
        struct { float f{}; std::uint32_t u{}; } data;
    };
    Setting fade{{5000.f}}, high{{70000.f}}, mesh{{1024.f}}, trees{{0.f, 120u}};
    unsigned lookups{};
    auto find = [&](std::string_view key) -> Setting* {
        ++lookups;
        if (key == "fTreeLoadDistance:TerrainManager") return &fade;
        if (key == "fMeshLODLevel2FadeDist:Display") return &mesh;
        if (key == "fMeshLODLevel2FadeTreeDistance:Display") return &high;
        if (key == "uiMaxSkinnedTreesToRender:Trees") return &trees;
        return nullptr;
    };
    Config cfg;
    Session s;
    auto apply = [&](int percent, bool active = true, bool exterior = true) {
        SetNativeDetailBoost(percent);
        s.Advance(Consume(), cfg, active, 0, 1000, {}, exterior, 25);
        s.nativeDetail.Apply(s.state.nativeDetailBoost, find);
    };
    apply(0);
    CHECK(lookups == 0);
    apply(100);
    CHECK(fade.data.f == 100000.f);
    CHECK(mesh.data.f == 65536.f);
    CHECK(high.data.f == 70000.f);
    CHECK(trees.data.u == 4000u);
    apply(50);
    CHECK(fade.data.f == 52500.f);
    CHECK(mesh.data.f == 33280.f);
    CHECK(high.data.f == 70000.f);
    CHECK(trees.data.u == 2060u);
    CHECK(lookups == 12);
    apply(0);
    CHECK(fade.data.f == 5000.f);
    CHECK(mesh.data.f == 1024.f);
    CHECK(high.data.f == 70000.f);
    CHECK(trees.data.u == 120u);
    fade.data.f = 6000.f;
    trees.data.u = UINT32_MAX;
    apply(100);
    CHECK(lookups == 24);
    CHECK(fade.data.f == 100000.f);
    CHECK(trees.data.u == UINT32_MAX);
    // Toggling SkyrimNanite off via F9 in an exterior keeps native detail boost alive.
    cfg.enabled = false;
    apply(100, false, true);
    CHECK(fade.data.f == 100000.f);
    CHECK(s.state.nativeDetailBoost == 100);
    cfg.enabled = true;
    SECTION("reset") { s.Reset(); }
    SECTION("left exterior restores") { apply(99, false, false); }
    SECTION("locked requests are ignored") { cfg.debugMode = 1; apply(90, true, true); }
    CHECK(fade.data.f == 6000.f);
    CHECK(mesh.data.f == 1024.f);
    CHECK(high.data.f == 70000.f);
    CHECK(trees.data.u == UINT32_MAX);
    CHECK(s.state.nativeDetailBoost == 0);
}

TEST_CASE("Original texture requests require full geometry and never mislabel a pending shot", "[photo][controls]") {
    using namespace snan::skse::photo;
    Session s;
    Config cfg;
    s.Advance(Command::ToggleSources, cfg, true, 0, 1000);
    REQUIRE_FALSE(s.state.sources);
    REQUIRE_FALSE(s.state.full);
    s.Advance(Command::ToggleSources, cfg, true, 32, 1200);
    CHECK(s.state.sources);
    CHECK(s.state.full);
    s.Advance(Command::Capture, cfg, true, 32, 1400, {TextureState::Loading});
    CHECK_FALSE(s.state.busy);
    CHECK_FALSE(s.BeginCapture());
    const TextureStatus ready{TextureState::Ready, 100, 101, 400};
    REQUIRE(s.Advance(Command::None, cfg, true, 32, 1500, ready));
    CHECK(s.state.textures.loaded == 100);
    CHECK(std::string_view(s.state.message).contains("fallback"));
    s.Advance(Command::Capture, cfg, true, 32, 1700, ready);
    REQUIRE(s.BeginCapture());
    s.Advance(Command::None, cfg, true, 32, 1800, ready);
    s.Advance(Command::ToggleSources, cfg, true, 32, 2000, ready);
    CHECK_FALSE(s.state.sources);
    CHECK(s.state.full);
    const auto* reused = s.Advance(Command::ToggleSources, cfg, true, 32, 2200, ready);
    REQUIRE(reused);
    CHECK(std::string_view(reused) == "Source textures on with atlas fallbacks");
    CHECK(s.state.textures.state == TextureState::Ready);
    CHECK_FALSE(s.Advance(Command::None, cfg, true, 32, 2210, ready));
    s.Advance(Command::ToggleGeometry, cfg, true, 32, 2400, ready);
    CHECK_FALSE(s.state.sources);
    CHECK_FALSE(s.state.full);
    s.Advance(Command::ToggleSources, cfg, true, 32, 2600);
    s.Advance(Command::None, cfg, true, 32, 2700, {TextureState::Failed});
    CHECK_FALSE(s.state.sources);
    CHECK(s.state.full);
    s.Advance(Command::ToggleSources, cfg, true, 32, 2800);
    s.Advance(Command::None, cfg, false, 32, 3000, ready);
    CHECK_FALSE(s.state.sources);
    CHECK_FALSE(s.state.full);
    CHECK(s.state.textures.state == TextureState::Off);
}

TEST_CASE("The one-pixel photo comparison never changes configured detail", "[photo][controls]") {
    using namespace snan::skse::photo;
    Session s;
    Config cfg;
    cfg.errorThresholdPx = 2.f;
    s.Advance(Command::ToggleDetail, cfg, true, 0, 1000);
    CHECK(s.state.AdaptiveErrorPx() == 1.f);
    CHECK(cfg.errorThresholdPx == 2.f);
    s.Advance(Command::ToggleGeometry, cfg, true, 32, 1020);
    CHECK(s.state.full);
    CHECK(s.state.AdaptiveErrorPx() == 2.f);
    s.Advance(Command::ToggleGeometry, cfg, true, 32, 1040);
    CHECK(s.state.AdaptiveErrorPx() == 1.f);
    s.Advance(Command::None, cfg, false, 0, 1060);
    CHECK_FALSE(s.state.detailed);
    CHECK(s.state.AdaptiveErrorPx() == 2.f);
    cfg.errorThresholdPx = .8f;
    s.Advance(Command::ToggleDetail, cfg, true, 0, 1080);
    CHECK_FALSE(s.state.detailed);
    CHECK(s.state.AdaptiveErrorPx() == .8f);
}

TEST_CASE("Only the next exterior traversal can take over from private feedback", "[prewarm]") {
    const BenchmarkPose pose{{10, 20, 30, 0, 1, 0, 0, 0, 1}, 65.f};
    Config cfg;
    CHECK_FALSE(cfg.UsesPrewarm());
    const auto normal = cfg.BenchmarkPreset();
    cfg.backgroundUpload = false;
    CHECK(cfg.BenchmarkPreset() != normal);
    cfg.backgroundUpload = true;
    cfg.prewarmBeforeSuppression = true;
    CHECK(cfg.UsesPrewarm());
    CHECK(cfg.BenchmarkPreset() != normal);
    DistantHandoff h;
    CHECK(h.Begin(10, 60, cfg, pose, true, true)); // unknown prior state
    CHECK_FALSE(h.Visible());
    CHECK(h.Matches(10, 60));
    CHECK_FALSE(h.Matches(11, 60));
    CHECK_FALSE(h.Matches(10, 61));
    h.warmed = true;
    CHECK_FALSE(h.Begin(11, 60, cfg, pose, false, false)); // still streaming
    CHECK_FALSE(h.Visible());
    h.warmed = true;
    CHECK_FALSE(h.Visible()); // no same-frame switch
    const auto pending = h;
    CHECK(h.Begin(12, 60, cfg, pose, false, true)); // reset Hi-Z at transfer
    CHECK(h.Visible());
    auto moved = pose;
    moved.values[1] += 60;
    CHECK_FALSE(h.Begin(13, 60, cfg, moved, true, false)); // ongoing streaming does not flap
    CHECK(h.Visible());
    CHECK(h.Begin(14, 60, cfg, moved, false, true)); // no live main, even if reflections ran
    CHECK_FALSE(h.Visible());
    CHECK(h.Begin(15, 60, cfg, moved, false, true)); // stale feedback alone cannot hand off
    CHECK_FALSE(h.Visible());

    auto reject = [&](std::uint64_t frame, std::uint32_t world, const Config& settings, const BenchmarkPose& camera) {
        auto interrupted = pending;
        CHECK(interrupted.Begin(frame, world, settings, camera, false, true));
        CHECK_FALSE(interrupted.Visible());
        CHECK_FALSE(interrupted.warmed);
    };
    reject(13, 60, cfg, pose); // gap
    reject(12, 61, cfg, pose);
    reject(12, 0, cfg, pose); // loading or map
    reject(12, 60, cfg, {});
    moved.values[1] += 4096;
    reject(12, 60, cfg, moved);
    moved = pose;
    moved.values[4] = -1;
    reject(12, 60, cfg, moved);
    moved = pose;
    moved.fov += 25;
    reject(12, 60, cfg, moved);
    auto settings = cfg;
    settings.errorThresholdPx = 1.f;
    reject(12, 60, settings, pose);
    settings = cfg;
    settings.distantRenderScale = .75f;
    reject(12, 60, settings, pose);
    settings = cfg;
    settings.wideDetail = true;
    reject(12, 60, settings, pose);
    settings = cfg;
    settings.forceVanillaLODSuppression = true;
    CHECK_FALSE(settings.UsesPrewarm());
    settings = cfg;
    settings.LockBenchmarkMode(true);
    CHECK_FALSE(settings.UsesPrewarm());
    settings = cfg;
    settings.suppressVanillaTreeLOD = settings.suppressVanillaObjectLOD = false;
    CHECK_FALSE(settings.UsesPrewarm());
    settings.captureImageStages = ImageTraceMode::Reference;
    settings.captureSceneColor = settings.matchImageFog = true;
    CHECK(settings.ImageTrace() == ImageTraceMode::Reference);
    reject(12, 60, settings, pose);
}

TEST_CASE("A visible exterior keeps its roots on turns but discards old occlusion", "[prewarm]") {
    const BenchmarkPose pose{{10, 20, 30, 0, 1, 0, 0, 0, 1}, 65.f};
    Config cfg;
    cfg.prewarmBeforeSuppression = true;
    DistantHandoff h;
    REQUIRE(h.Begin(1, 60, cfg, pose, false, false));
    h.warmed = true;
    const auto pending = h;
    REQUIRE(h.Begin(2, 60, cfg, pose, false, true));
    REQUIRE(h.Visible());

    auto checkTurn = [&](const BenchmarkPose& camera) {
        auto cold = pending;
        CHECK(cold.Begin(2, 60, cfg, camera, false, true));
        CHECK_FALSE(cold.Visible()); // old private result does not authorize this view
        auto visible = h;
        CHECK(visible.Begin(3, 60, cfg, camera, true, false)); // invalidate Hi-Z
        CHECK(visible.Visible());
        CHECK_FALSE(visible.Begin(4, 60, cfg, camera, true, false)); // new history is usable
        CHECK(visible.Visible());
        CHECK(visible.Begin(5, 60, cfg, pose, false, true));
        CHECK_FALSE(visible.Visible()); // missed main pass still revokes the handoff
    };
    auto next = pose;
    next.values[4] = -1;
    checkTurn(next);
    next = pose;
    next.values[8] = -1;
    checkTurn(next);
    next = pose;
    next.fov += 10;
    checkTurn(next);

    auto reject = [&](std::uint64_t frame, std::uint32_t world, const Config& settings, const BenchmarkPose& camera) {
        auto visible = h;
        CHECK(visible.Begin(frame, world, settings, camera, true, true));
        CHECK_FALSE(visible.Visible());
    };
    reject(4, 60, cfg, next);
    reject(3, 61, cfg, next);
    reject(3, 0, cfg, next);
    next.values[0] += 4096;
    reject(3, 60, cfg, next);
    next = pose;
    next.values[4] = 0;
    reject(3, 60, cfg, next);
    next.values[5] = 1; // coincident up and forward
    reject(3, 60, cfg, next);
    next = pose;
    next.values[1] = std::numeric_limits<float>::quiet_NaN();
    reject(3, 60, cfg, next);
    cfg.enableHiZ = !cfg.enableHiZ;
    reject(3, 60, cfg, pose);
}

TEST_CASE("Native fog can take over only after the same targets and the immediately previous pass", "[fog]") {
    int objects[6]{};
    SkyrimFrameSnapshot f;
    f.frameNumber = 113;
    f.worldspaceFormId = 0x3c;
    f.rtWidth = 3413;
    f.rtHeight = 960;
    f.viewport = {0, 0, 3413, 960, 0, 1};
    f.settings.matchImageFog = true;
    f.mainRTV = reinterpret_cast<ID3D11RenderTargetView*>(&objects[0]);
    f.mainDSV = reinterpret_cast<ID3D11DepthStencilView*>(&objects[1]);
    f.postZCopyDSV = reinterpret_cast<ID3D11DepthStencilView*>(&objects[2]);
    f.depthSRV = reinterpret_cast<ID3D11ShaderResourceView*>(&objects[3]);
    const auto prior = ImageFogHistory::Candidate(f, true, true);
    CHECK_FALSE(prior.Follows({}));
    CHECK_FALSE(prior.Follows(prior));
    ++f.frameNumber;
    CHECK(ImageFogHistory::Candidate(f, true, true).Follows(prior));
    CHECK_FALSE(ImageFogHistory::Candidate(f, false, true).Follows(prior));
    CHECK_FALSE(ImageFogHistory::Candidate(f, true, false).Follows(prior));
    auto reject = [&](auto change) {
        auto frame = f;
        change(frame);
        CHECK_FALSE(ImageFogHistory::Candidate(frame, true, true).Follows(prior));
    };
    reject([](auto& q) { ++q.frameNumber; });
    reject([](auto& q) { ++q.worldspaceFormId; });
    reject([](auto& q) { q.settings.enabled = false; });
    reject([](auto& q) { q.isWaterReflectionPass = true; });
    reject([](auto& q) { q.settings.syncMainCopies = false; });
    reject([](auto& q) { q.settings.matchImageFog = false; });
    reject([](auto& q) { q.settings.repairWaterHorizon = false; });
    reject([](auto& q) { q.settings.debugMode = 1; });
    auto split = f;
    split.settings.debugMode = 1;
    split.settings.debugSplit = .5f;
    CHECK(ImageFogHistory::Candidate(split, true, true).Follows(prior));
    reject([](auto& q) { q.depthSRV = nullptr; });
    reject([](auto& q) { q.postZCopyDSV = nullptr; });
    reject([](auto& q) { q.mainDSV = q.postZCopyDSV; });
    reject([](auto& q) { q.postZCopyDSV = q.mainDSV; });
    reject([&](auto& q) { q.mainRTV = reinterpret_cast<ID3D11RenderTargetView*>(&objects[4]); });
    reject([](auto& q) { q.viewport.TopLeftX = 1; });
    reject([](auto& q) { q.viewport.MaxDepth = .5f; });
    reject([](auto& q) { q.viewport.Width -= 1; });
    reject([](auto& q) { q.viewport.Width = float(++q.rtWidth); });

    CHECK_FALSE(ImageFogHistory::Candidate(f, true, true, true).Follows(prior));
    f.rtWidth = 5120;
    f.rtHeight = 1440;
    const auto cs = ImageFogHistory::Candidate(f, true, true, true);
    ++f.frameNumber;
    CHECK(ImageFogHistory::Candidate(f, true, true, true).Follows(cs));
    CHECK_FALSE(ImageFogHistory::Candidate(f, true, true).Follows(cs));
    CHECK_FALSE(ImageFogHistory::Candidate(f, false, true, true).Follows(cs));
    --f.viewport.Width;
    CHECK_FALSE(ImageFogHistory::Candidate(f, true, true, true).Follows(cs));
    f.viewport.Width = 5121;
    CHECK_FALSE(ImageFogHistory::Candidate(f, true, true, true).world);
    f.viewport.Width = std::numeric_limits<float>::quiet_NaN();
    CHECK_FALSE(ImageFogHistory::Candidate(f, true, true, true).world);
    f.viewport.Width = 3413;
    f.viewport.Height = 0;
    CHECK_FALSE(ImageFogHistory::Candidate(f, true, true, true).world);
}

TEST_CASE("Image-space sunlight affects exterior direct light independently of ENB", "[sunlight]") {
    SkyrimFrameSnapshot f;
    f.sunColor = {0.5f, 0.25f, 2.f};
    f.sunAmbient = {0.3f, 0.4f, 0.5f};
    f.directionalAmbientTransform[0].w = 0.4f;
    f.fogPower = 0.625f;
    for (float invalid : {-1.f, std::numeric_limits<float>::quiet_NaN(),
                          std::numeric_limits<float>::infinity(), std::numeric_limits<float>::max()}) {
        f.ApplyImageSpaceSunlight(invalid);
        CHECK(f.sunColor.x == 0.5f);
        CHECK(f.sunColor.z == 2.f);
    }
    for (float scale : {0.f, 0.5f, 1.f, 1.5f, 2.2f, 4.f}) {
        auto frame = f;
        frame.ApplyImageSpaceSunlight(scale);
        CHECK(frame.sunColor.x == 0.5f * scale);
        CHECK(frame.sunColor.y == 0.25f * scale);
        CHECK(frame.sunColor.z == 2.f * scale);
        CHECK(frame.sunAmbient.x == 0.3f);
        CHECK(frame.directionalAmbientTransform[0].w == 0.4f);
        CHECK(frame.fogPower == 0.625f);
        ExteriorLighting{0.5f, 0.75f, 1.f, 1.f}.Apply(frame);
        CHECK(frame.sunColor.x == 0.5f * scale * 0.75f);
        CHECK(frame.directionalAmbientTransform[0].w == 0.2f);
    }
}

TEST_CASE("Independent launches agree on every retained engine slot", "[benchmark]") {
    const auto base = BenchmarkPlugins::FromSlots({"skyrim.esm", "a.esp", "b.esp"}, {"c.esl"});
    const auto generated = BenchmarkPlugins::FromSlots(
        {"skyrim.esm", "dyndolod.esm", "a.esp", "b.esp", "dyndolod.esp"}, {"occlusion.esp", "c.esl"});
    CHECK(base.generatedMask == 0);
    CHECK(generated.generatedMask == 7);
    CHECK(base.commonOrder != 0);
    CHECK(base.commonOrder == generated.commonOrder);
    CHECK(base.commonOrder != BenchmarkPlugins::FromSlots({"skyrim.esm", "b.esp", "a.esp"}, {"c.esl"}).commonOrder);
    CHECK(base.commonOrder != BenchmarkPlugins::FromSlots({"skyrim.esm", "a.esp"}, {"b.esp", "c.esl"}).commonOrder);
    CHECK(base.commonOrder != BenchmarkPlugins::FromSlots({"skyrim.esm", "a.esp", "d.esp"}, {"c.esl"}).commonOrder);
    CHECK(BenchmarkPlugins::FromSlots({"skyrim.esm", ""}, {}).commonOrder == 0);
    CHECK(BenchmarkPlugins::FromSlots({"skyrim.esm"}, {"skyrim.esm"}).commonOrder == 0);
}

TEST_CASE("Frame audit detects camera movement even if both endpoints match", "[benchmark]") {
    BenchmarkPose pose{{10, 20, 30, 0, 1, 0, 0, 0, 1}, 65.f};
    WindowAudit audit;
    audit.Add(pose);
    auto shifted = pose;
    shifted.values[1] += 17.f;
    shifted.values[4] = .5f;
    audit.Add(shifted);
    audit.Add(pose);
    CHECK(audit.Span(0, 3) == 17);
    CHECK(audit.Span(3, 9) == .5f);
    CHECK(audit.invalidPose == 0);
    audit.Add({});
    shifted.fov = 71.f;
    audit.Add(shifted);
    shifted.values[2] = std::numeric_limits<float>::quiet_NaN();
    audit.Add(shifted);
    CHECK(audit.invalidPose == 3);
    audit.ObserveMemory(2048, 8000);
    audit.ObserveMemory(1024, 7500);
    CHECK(audit.peakLocal == 2048);
    CHECK(audit.budget == 7500);
    FrameBenchmark b;
    b.Record(1, true, 17.);
    b.Record(1, false, 120.);
    CHECK(b.audit.resets == 1);
    CHECK(b.audit.skipped == 1);
    b.Record(2, true, 25.);
    CHECK(b.audit.resets == 0);
    CHECK(b.audit.skipped == 0);
}

TEST_CASE("Hitch timing charges nested scans once and keeps the completed frame's metadata", "[hitch][benchmark]") {
    using Part = FrameHitch::Part;
    const auto at = [](int ms) { return FrameHitch::Time{} + std::chrono::milliseconds(ms); };
    FrameHitch trace;
    CHECK_FALSE(trace.Boundary(20, true, at(0)));
    const auto outer = trace.Enter(Part::Prepare, at(1));
    trace.Enter(outer, at(4));
    trace.Enter(Part::Main, at(14));
    const auto mainPass = trace.Enter(Part::Cells, at(17));
    const auto cells = trace.Enter(Part::Refs, at(18));
    trace.Enter(cells, at(88));
    trace.Enter(mainPass, at(89));
    trace.NoteGrass(9, 10, 2.5);
    trace.NoteGrass(10, 10, 2.5); // a later pass sees the same last-window time
    trace.NoteStreaming(3.5, 1.75, 6, 12, true);
    trace.Enter(outer, at(99));
    trace.Enter(Part::End, at(100));
    trace.Enter(outer, at(109));
    auto hit = trace.Boundary(21, true, at(120));
    REQUIRE(hit);
    CHECK(hit->frame == 20);
    CHECK(hit->totalMs == 120);
    CHECK((*hit)[Part::Prepare] == 3);
    CHECK((*hit)[Part::Main] == 13);
    CHECK((*hit)[Part::Cells] == 2);
    CHECK((*hit)[Part::Refs] == 70);
    CHECK((*hit)[Part::End] == 9);
    CHECK((*hit)[Part::Other] == 23);
    CHECK(hit->scans == 1);
    CHECK(hit->grassUpdates == 1);
    CHECK(hit->grassMs == 2.5);
    CHECK(hit->streamMs == 3.5);
    CHECK(hit->streamWaitMs == 1.75);
    CHECK(hit->streamed == 6);
    CHECK(hit->pending == 12);
    CHECK(hit->poolBlocked);
    hit = trace.Boundary(22, true, at(230));
    REQUIRE(hit);
    CHECK(hit->frame == 21);
    CHECK(hit->scans == 0);
    CHECK(hit->grassMs == 0);
    CHECK(hit->streamed == 0);
    CHECK_FALSE(hit->poolBlocked);
    CHECK((*hit)[Part::Other] == 110);
}

TEST_CASE("Hitch timing ignores interruptions and steady low FPS and limits bursts", "[hitch][benchmark]") {
    FrameHitch trace;
    unsigned frame{};
    FrameHitch::Time now{};
    auto step = [&](int ms, bool enabled = true) {
        now += std::chrono::milliseconds(ms);
        return trace.Boundary(++frame, enabled, now);
    };
    CHECK_FALSE(step(2000));
    CHECK_FALSE(step(49));
    CHECK(step(50));
    CHECK_FALSE(step(4000, false));
    CHECK_FALSE(trace.Active());
    CHECK_FALSE(step(4000));
    ++frame;
    CHECK_FALSE(step(4000));
    for (int i = 0; i < 4; ++i) CHECK(step(120));
    CHECK_FALSE(step(120));
    CHECK_FALSE(step(120));
    const auto next = step(450);
    REQUIRE(next);
    CHECK(next->skipped == 2);
    for (int i = 0; i < 60; ++i) CHECK_FALSE(step(55));
    CHECK(step(110));
}

TEST_CASE("Traversal counts stalls and loading even when no scene can be drawn", "[benchmark]") {
    TraversalBenchmark t;
    BenchmarkPose eye{{10, 20, 30, 0, 1, 0, 0, 0, 1}, 65.f};
    t.Start(9, 60, eye);
    eye.values[0] += 30;
    t.Record(20, 60, true, false, false, eye, true);
    t.Record(310, 0, false, false, true, {}, true);
    CHECK(t.fallback == 1);
    CHECK(t.disabled == 1);
    CHECK(t.inactive == 0);
    t.Record(55, 0, true, true, true, {}, true);
    eye.values[1] += 100000;
    t.Record(120, 60, true, false, true, eye, true);
    CHECK(t.disabled == 1);
    CHECK(t.distance == 30);
    CHECK(t.fallback == 1);
    CHECK(t.inactive == 1);
    CHECK(t.interiors == 1);
    CHECK(t.transitions == 2);
    CHECK(t.over50 == 3);
    CHECK(t.over100 == 2);
    CHECK(t.worst == 310);
    CHECK(t.elapsed == 505);
    CHECK(t.P99() == 310);
    t.Start(10, 60, eye);
    CHECK(t.disabled == 0);
    for (size_t i = 0; i <= TraversalBenchmark::maxFrames; ++i)
        t.Record(16, 60, true, false, false, eye);
    CHECK(t.overflow == 1);
    CHECK(t.intervals.size() == TraversalBenchmark::maxFrames);
    CHECK(t.inactive == 0);
    t.Start(0, 0, {});
    CHECK(t.intervals.empty());
}

TEST_CASE("Traversal associates completion with the preceding frame across an interior", "[benchmark]") {
    TraversalBenchmark t;
    BenchmarkPose eye{{10, 20, 30, 0, 1, 0, 0, 0, 1}, 65.f};
    t.Start(8, 60, eye);
    t.Record(11, 0, true, true, false, {});
    t.Record(90, 0, false, false, true, {});
    t.Record(120, 60, true, false, true, eye);
    t.Record(13, 60, true, false, false, eye);
    CHECK(t.transitions == 2);
    CHECK(t.interiors == 1);
    CHECK(t.inactive == 1);
    CHECK(t.fallback == 0);
    CHECK(t.audit.poses == 2);
    CHECK(t.audit.invalidPose == 0);
    CHECK(t.elapsed == 234);
}

TEST_CASE("Traversal retains every private frame as a timed fallback", "[benchmark][prewarm]") {
    TraversalBenchmark t;
    BenchmarkPose eye{{10, 20, 30, 0, 1, 0, 0, 0, 1}, 65.f};
    t.Start(8, 60, eye);
    eye.values[1] += 100;
    t.Record(300, 60, true, false, true, eye);
    CHECK(t.fallback == 1);
    CHECK(t.elapsed == 300);
    CHECK(t.distance == 100);
    t.Record(12, 60, true, false, false, eye);
    CHECK(t.intervals.size() == 2);
    CHECK(t.fallback == 1);
    CHECK(t.worst == 300);
    CHECK(t.elapsed == 312);
}

TEST_CASE("Traversal classifies non-world transition frames as timed inactive while preserving real fallbacks",
          "[benchmark]") {
    TraversalBenchmark t;
    BenchmarkPose eye{{10, 20, 30, 0, 1, 0, 0, 0, 1}, 65.f};
    t.Start(601, 60, eye);
    // Mid-frame LoadingMenu entry: previous frame skipped exterior world draw (exteriorRendered=false).
    t.Record(40, 0, false, false, true, {}, false, false);
    // Loading screen frame + interior frame.
    t.Record(120, 0, true, true, true, {}, false, false);
    t.Record(25, 0, false, false, true, {}, false, false);
    // LoadingMenu closes (active=true, world=60), but Skyrim draws loading camera for 2 frames before WorldRootCamera.
    t.Record(18, 60, true, false, true, eye, false, false);
    t.Record(19, 60, true, false, true, eye, false, false);
    t.Record(17, 60, true, false, true, eye, false, false);
    // First real exterior WorldRootCamera frame draws replacement cleanly (missed=false, exteriorRendered=true).
    eye.values[0] += 50;
    t.Record(32, 60, true, false, false, eye, false, true);
    CHECK(t.transitions == 2);
    CHECK(t.interiors == 1);
    CHECK(t.inactive == 5);
    CHECK(t.fallback == 0);
    CHECK(t.elapsed == 271);
    CHECK(t.worst == 120);
    CHECK(t.over100 == 1);
    CHECK(t.distance == 50);
    // A real exterior frame that fails to draw replacement still counts as fallback.
    t.Record(33, 60, true, false, true, eye, false, true);
    CHECK(t.fallback == 1);
}

TEST_CASE("Run markers and observer roles are not quality settings", "[benchmark]") {
    Config c;
    const auto base = c.BenchmarkPreset();
    c.benchmarkRun = 101;
    c.LockBenchmarkMode(true);
    REQUIRE_FALSE(c.enabled);
    CHECK(c.BenchmarkPreset() == base);
    c.traversalRun = 502;
    CHECK(c.BenchmarkPreset() == base);
    CHECK(c.grassBrightness == 1.f);
    c.grassBrightness = 1.5f;
    CHECK(c.BenchmarkPreset() != base);
    c.grassBrightness = 1.f;
    CHECK(c.BenchmarkPreset() == base);
    CHECK(c.directionalSnowStrength == 1.f);
    CHECK(c.treeCanopyFadeDistance == 0.f);
    c.directionalSnowStrength = 0.35f;
    const auto softerSnow = c.BenchmarkPreset();
    CHECK(softerSnow != base);
    c.directionalSnowStrength = 1.f;
    c.treeCanopyFadeDistance = 8145.f;
    CHECK(c.BenchmarkPreset() != base);
    CHECK(c.BenchmarkPreset() != softerSnow);
    c.treeCanopyFadeDistance = 0.f;
    CHECK(c.BenchmarkPreset() == base);
    for (auto option : {&Config::enbShading, &Config::nativeDetail, &Config::distantSunShadows, &Config::landSurface,
                        &Config::smoothCellHandoff, &Config::wideDetail, &Config::predictiveStreaming,
                        &Config::shadowOverlap, &Config::staticLights, &Config::surfaceMasks, &Config::compactWorkBuffers,
                        &Config::doubleTriangleCapacity, &Config::nativeLighting, &Config::groundShadows}) {
        CHECK_FALSE(c.*option);
        c.*option = true;
        CHECK(c.BenchmarkPreset() != base);
        c.*option = false;
    }
    c.enableDistantFx = false;
    CHECK(c.BenchmarkPreset() != base);
    c.enableDistantFx = true;
    c.objectHandoff = false;
    CHECK(c.BenchmarkPreset() != base);
    c.objectHandoff = true;
    c.preserveNativeDepthTies = !c.preserveNativeDepthTies;
    CHECK(c.BenchmarkPreset() != base);
    c.preserveNativeDepthTies = !c.preserveNativeDepthTies;
    c.geometryPoolMB = 64;
    CHECK(c.BenchmarkPreset() != base);
    WindowAudit a;
    a.ObservePreset(base, true);
    a.ObservePreset(base, true);
    CHECK(a.changes == 0);
    a.ObservePreset(c.BenchmarkPreset(), true);
    a.ObservePreset(base, true);
    a.ObservePreset(base, false);
    CHECK(a.changes == 3);
}

TEST_CASE("Reference-only benchmark mode cannot toggle replacement geometry or diagnostic effects", "[benchmark]") {
    Config c;
    c.forceVanillaLODSuppression = c.enableShadowCascadeBatching = c.enablePointSpotShadowBatching = true;
    c.captureFrame = c.benchmarkRun = 32;
    c.captureImageStages = ImageTraceMode::Replacement;
    c.ribbonProbe = RibbonProbe::HideNamed;
    c.LockBenchmarkMode(true);
    CHECK(c.benchmarkReferenceOnly);
    CHECK_FALSE(c.enabled);
    CHECK_FALSE(c.forceVanillaLODSuppression);
    CHECK_FALSE(c.enableShadowCascadeBatching);
    CHECK_FALSE(c.enablePointSpotShadowBatching);
    CHECK(c.benchmarkRun == 32);
    CHECK(c.captureFrame == 0);
    CHECK(c.captureImageStages == ImageTraceMode::Off);
    CHECK(c.ribbonProbe == RibbonProbe::Off);
}

TEST_CASE("Frame benchmark requires a warm contiguous window and includes long frames") {
    FrameBenchmark b;
    for (unsigned i = 0; i < 600; ++i)
        REQUIRE_FALSE(b.Record(0, true, 12));
    for (unsigned i = 0; i < 250; ++i)
        REQUIRE_FALSE(b.Record(1, true, 12));
    REQUIRE_FALSE(b.Record(1, false, 15));
    for (unsigned i = 0; i < FrameBenchmark::warmup; ++i)
        REQUIRE_FALSE(b.Record(1, true, 100));
    for (unsigned i = 0; i < 499; ++i)
        REQUIRE_FALSE(b.Record(1, true, i < 4 ? 100 : 10));
    const auto result = b.Record(1, true, 600);
    REQUIRE(result);
    CHECK(result->medianMs == 10);
    CHECK(result->p99Ms == 10);
    CHECK(result->meanMs == 11.9);
    CHECK(result->lowFps == 5);
    CHECK_FALSE(b.Record(1, true, 10));
    CHECK_FALSE(b.Record(2, true, 10));
    CHECK(b.count == 1);
}

TEST_CASE("Lighting captures require a coherent reference or replacement view", "[fog]") {
    Config settings;
    CHECK(settings.ImageTrace() == ImageTraceMode::Off);
    settings.captureImageStages = ImageTraceMode::Reference;
    settings.matchImageFog = settings.captureSceneColor = true;
    CHECK(settings.ImageTrace() == ImageTraceMode::Off);
    settings.suppressVanillaObjectLOD = false;
    CHECK(settings.ImageTrace() == ImageTraceMode::Off);
    settings.suppressVanillaTreeLOD = false;
    CHECK(settings.ImageTrace() == ImageTraceMode::Reference);
    settings.captureFrame = 3;
    CHECK(settings.ImageTrace() == ImageTraceMode::Reference);
    settings.benchmarkRun = 8;
    CHECK(settings.ImageTrace() == ImageTraceMode::Off);
    settings.benchmarkRun = 0;
    settings.captureImageStages = ImageTraceMode::Replacement;
    CHECK(settings.ImageTrace() == ImageTraceMode::Off);
    settings.suppressVanillaTreeLOD = settings.suppressVanillaObjectLOD = true;
    CHECK(settings.ImageTrace() == ImageTraceMode::Replacement);
    settings.ribbonProbe = RibbonProbe::Trace;
    CHECK(settings.ImageTrace() == ImageTraceMode::Off);
    settings.ribbonProbe = RibbonProbe::Off;
    settings.repairWaterHorizon = false;
    CHECK(settings.ImageTrace() == ImageTraceMode::Off);
}

TEST_CASE("Live inspection modes, split limits and the disabled fast path", "[inspection]") {
    const auto path = std::filesystem::current_path() / ("inspection-" + std::to_string(GetCurrentProcessId()) + ".ini");
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() { std::error_code ec; std::filesystem::remove(path, ec); }
    } cleanup{path};
    const auto read = [&](std::string values) {
        std::ofstream(path) << "[SkyrimNanite]\n" << values;
        const auto loaded = Config::Load(path);
        REQUIRE(loaded);
        return *loaded;
    };
    const auto defaults = read("");
    CHECK(defaults.debugMode == 0);
    CHECK(defaults.debugSplit == 0.f);
    CHECK(defaults.debugSplitFeatherPx == 0.f);
    CHECK_FALSE(defaults.debugSplitSweep);
    for (unsigned mode = 0; mode < Config::debugModeCount; ++mode) {
        const auto plain = read("DebugMode=" + std::to_string(mode));
        CHECK(plain.debugMode == mode);
        CHECK(plain.UsesLitView() == (mode == 0));
        auto c = read("DebugMode=" + std::to_string(mode) +
                      "\nDebugSplit=.48\nDebugSplitFeatherPx=182.75\nDebugSplitSweep=true\n");
        CHECK(c.UsesLitView());
        CHECK(c.debugSplit == .48f);
        CHECK(c.debugSplitFeatherPx == 182.75f);
        CHECK(c.debugSplitSweep);
        if (mode == 0) {
            CHECK(c.BenchmarkPreset() == defaults.BenchmarkPreset());
            CHECK(c.DebugPosition(3.5) == 0.f);
        } else {
            CHECK(c.DebugPosition(0) == .08f);
            CHECK(c.DebugPosition(3.5) == .92f);
            CHECK(c.DebugPosition(7) == .08f);
            c.debugSplitSweep = false;
            CHECK(c.DebugPosition(3.5) == .48f);
        }
    }
    const auto high = read("DebugMode=8\nDebugSplit=1.3\nDebugSplitFeatherPx=480\n");
    CHECK(high.debugMode == 0);
    CHECK(high.debugSplit == 1.f);
    CHECK(high.debugSplitFeatherPx == 400.f);
    for (auto bad : {"-1", "nan", "inf", "foo"}) {
        const auto c = read(std::string("DebugSplit=") + bad + "\nDebugSplitFeatherPx=" + bad);
        CHECK(c.debugSplit == 0.f);
        CHECK(c.debugSplitFeatherPx == 0.f);
    }
}

TEST_CASE("INI overrides, defaults and invalid numeric settings") {
    const auto path = std::filesystem::current_path() / ("skse-unit-" + std::to_string(GetCurrentProcessId()) + ".ini");
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    } cleanup{path};
    REQUIRE_FALSE(Config::Load(path));
    std::ofstream(path)
        << "[SkyrimNanite]\nEnabled=false\nErrorThresholdPx=3.25\nDebugMode=5\n"
           "SuppressVanillaObjectLOD=false\nSuppressVanillaTreeLOD=false\nGuardNullObjectLodBlocks=false\nSuppressObjectLODViaDrawFilter=true\nPreserveTerrainLOD=false\n"
           "EnableHiZ=false\nSoftwareRaster=true\nForceSM5Raster=true\nEnableReverseZ=false\nEnableWaterReflections=false\nHotkeysRequireCtrlShift=false\nFreezeHandoffOnLoad=true\n"
           "GeometryPoolMB=0\nStreamBudgetMBPerFrame=16\nDiskBackedStreaming=false\nEnableDistantGrass=false\nEnableDistantNormals=false\nEnableDirectionalSnow=false\n"
           "DirectionalSnowStrength=0.35\nTreeCanopyFadeDistance=8145\n"
           "GrassMaxDistance=16000.5\nGrassBrightness=1.35\nEnableShadowCascadeBatching=true\nEnablePointSpotShadowBatching=true\n"
           "ShadowBatchIncludeTrees=false\nShadowBatchIncludeAlphaTest=true\nSyncMainCopies=false\n"
           "CaptureFrame=27\nPrewarmBeforeSuppression=true\nBackgroundUpload=false\n"
           "CaptureSceneColor=true\nCaptureImageStages=2\n"
           "EnableGrassLOD=true\n"
           "NativeGrassLimit=13750\nGrassFullDistance=20000\nGroundFadeSeconds=6\nTrackEnableParents=false\n"
           "ENBLighting=true\nENBShading=true\n"
           "TerrainShadows=true\nEnableDistantFX=false\n"
           "NativeDetail=true\nLandSurface=true\nDistantSunShadows=true\nGroundShadows=true\nSmoothCellHandoff=true\n"
           "ShadowOverlap=true\nStaticLights=true\nSurfaceMasks=true\nCompactWorkBuffers=true\n"
           "WideDetail=true\nPredictiveStreaming=true\nObjectHandoff=true\n"
           "OpaqueDetail=2\nHalfSizeTextures=1\n"
           "DistantRenderScale=0.75\nBenchmarkRun=9\nSceneDepthHiZ=true\nRepairWaterHorizon=false\nMatchImageFog=true\n"
           "TraversalRun=42\nBenchmarkReferenceOnly=true\nPreserveNativeDepthTies=true\n";
    auto config = Config::Load(path, {}, {.enb = true});
    REQUIRE(config);
    CHECK(config->geometryPoolMB == 0);
    CHECK(config->streamBudgetMBPerFrame == 16);
    CHECK_FALSE(config->diskBackedStreaming);
    CHECK_FALSE(config->enableDistantGrass);
    CHECK_FALSE(config->enableDistantNormals);
    CHECK_FALSE(config->enableDistantFx);
    CHECK_FALSE(config->enableDirectionalSnow);
    CHECK(config->directionalSnowStrength == 0.35f);
    CHECK(config->treeCanopyFadeDistance == 8145.f);
    CHECK(config->grassMaxDistance == 16000.5f);
    CHECK(config->grassBrightness == 1.35f);
    CHECK(config->nativeGrassLimit == 13750.f);
    CHECK(config->grassFullDistance == 20000.f);
    CHECK(config->groundFadeSeconds == 6.f);
    CHECK_FALSE(config->trackEnableParents);
    CHECK(config->enableShadowCascadeBatching);
    CHECK(config->enablePointSpotShadowBatching);
    CHECK_FALSE(config->shadowBatchIncludeTrees);
    CHECK(config->shadowBatchIncludeAlphaTest);
    CHECK_FALSE(config->syncMainCopies);
    CHECK_FALSE(config->enabled);
    CHECK_FALSE(config->suppressVanillaObjectLOD);
    CHECK_FALSE(config->suppressVanillaTreeLOD);
    CHECK_FALSE(config->guardNullObjectLodBlocks);
    CHECK(config->suppressObjectLODViaDrawFilter);
    CHECK_FALSE(config->preserveTerrainLOD);
    CHECK_FALSE(config->enableHiZ);
    CHECK(config->softwareRaster);
    CHECK(config->forceSm5Raster);
    CHECK_FALSE(config->enableReverseZ);
    CHECK_FALSE(config->enableWaterReflections);
    CHECK_FALSE(config->hotkeysRequireCtrlShift);
    CHECK(config->freezeHandoffOnLoad);
    CHECK(config->errorThresholdPx == 3.25f);
    CHECK(config->distantRenderScale == 0.75f);
    CHECK(config->captureFrame == 27);
    CHECK(config->prewarmBeforeSuppression);
    CHECK_FALSE(config->backgroundUpload);
    CHECK(config->captureSceneColor);
    CHECK(config->captureImageStages == ImageTraceMode::Reference);
    CHECK(config->ImageTrace() == ImageTraceMode::Off);
    CHECK(config->enableGrassLod);
    CHECK(config->enbLighting);
    CHECK(config->enbShading);
    CHECK(config->terrainShadows);
    CHECK(config->nativeDetail);
    CHECK(config->wideDetail);
    CHECK(config->predictiveStreaming);
    CHECK(config->landSurface);
    CHECK(config->distantSunShadows);
    CHECK(config->groundShadows);
    CHECK(config->smoothCellHandoff);
    CHECK(config->objectHandoff);
    CHECK(config->shadowOverlap);
    CHECK(config->staticLights);
    CHECK(config->surfaceMasks);
    CHECK(config->compactWorkBuffers);
    CHECK_FALSE(config->doubleTriangleCapacity);
    CHECK(config->opaqueDetail == 2);
    CHECK(config->halfTextures == Config::HalfTextures::Always);
    CHECK(config->benchmarkRun == 9);
    CHECK(config->traversalRun == 0);
    CHECK(config->benchmarkReferenceOnly);
    CHECK(config->preserveNativeDepthTies);
    CHECK(config->sceneDepthHiZ);
    CHECK_FALSE(config->repairWaterHorizon);
    CHECK(config->matchImageFog);
    CHECK(config->debugMode == 5);
    std::ofstream(path) << "[SkyrimNanite]\nCompactWorkBuffers=false\nDoubleTriangleCapacity=true\n";
    config = Config::Load(path);
    REQUIRE(config);
    CHECK(config->doubleTriangleCapacity);
    CHECK(config->compactWorkBuffers);
    std::ofstream(path) << "[SkyrimNanite]\nErrorThresholdPx=-1\nDebugMode=70\nGeometryPoolMB=-5\nStreamBudgetMBPerFrame=0\n"
                           "DirectionalSnowStrength=1.01\nTreeCanopyFadeDistance=-1\n"
                           "GrassMaxDistance=-3\nNativeGrassLimit=36000\nGrassFullDistance=-1\nGroundFadeSeconds=-2\nDistantRenderScale=0.1\nBenchmarkRun=-1\nTraversalRun=13\n";
    config = Config::Load(path);
    REQUIRE(config);
    CHECK(config->enabled);
    CHECK(config->distantRenderScale == 1.0f);
    CHECK(config->directionalSnowStrength == 1.f);
    CHECK(config->treeCanopyFadeDistance == 0.f);
    CHECK(config->benchmarkRun == 0);
    CHECK(config->traversalRun == 13);
    CHECK_FALSE(config->compactWorkBuffers);
    CHECK_FALSE(config->doubleTriangleCapacity);
    CHECK_FALSE(config->benchmarkReferenceOnly);
    CHECK_FALSE(config->preserveNativeDepthTies);
    CHECK(config->captureFrame == 0);
    CHECK_FALSE(config->prewarmBeforeSuppression);
    CHECK_FALSE(config->freezeHandoffOnLoad);
    CHECK(config->backgroundUpload);
    CHECK_FALSE(config->captureSceneColor);
    CHECK(config->captureImageStages == ImageTraceMode::Off);
    CHECK_FALSE(config->enableGrassLod);
    CHECK_FALSE(config->enbLighting);
    CHECK_FALSE(config->enbShading);
    CHECK_FALSE(config->terrainShadows);
    CHECK(config->opaqueDetail == 0);
    CHECK(config->halfTextures == Config::HalfTextures::SmallCards);
    CHECK_FALSE(config->sceneDepthHiZ);
    CHECK(config->repairWaterHorizon);
    CHECK_FALSE(config->matchImageFog);
    CHECK(config->geometryPoolMB == 256);
    CHECK(config->streamBudgetMBPerFrame == 8);
    CHECK(config->diskBackedStreaming);
    CHECK(config->enableDistantGrass);
    CHECK(config->nativeGrassLimit == 0.f);
    CHECK(config->grassFullDistance == 0.f);
    CHECK(config->groundFadeSeconds == 0.f);
    CHECK(config->trackEnableParents);
    CHECK(config->enableDistantNormals);
    CHECK(config->enableDistantFx);
    CHECK(config->enableDirectionalSnow);
    CHECK(config->grassMaxDistance == 36000.0f);
    CHECK(config->grassBrightness == 1.f);
    CHECK_FALSE(config->enableShadowCascadeBatching);
    CHECK_FALSE(config->enablePointSpotShadowBatching);
    CHECK(config->shadowBatchIncludeTrees);
    CHECK_FALSE(config->shadowBatchIncludeAlphaTest);
    CHECK(config->syncMainCopies);
    CHECK(config->guardNullObjectLodBlocks);
    CHECK_FALSE(config->suppressObjectLODViaDrawFilter);
    CHECK(config->errorThresholdPx == 2.f);
    CHECK_FALSE(config->softwareRaster);
    CHECK_FALSE(config->forceSm5Raster);
    CHECK(config->debugMode == 0);
    CHECK(config->ribbonProbe == RibbonProbe::Off);
    for (const auto* value : {"0.249", "2.001", "-1", "nan", "inf", "-inf", "bad"}) {
        CAPTURE(value);
        std::ofstream(path) << "[SkyrimNanite]\nGrassBrightness=" << value << '\n';
        config = Config::Load(path);
        REQUIRE(config);
        CHECK(config->grassBrightness == 1.f);
    }
    for (const auto value : {-1, 0, 1, 2, 3, 4, 5, 6, 7, 8}) {
        std::ofstream(path) << "[SkyrimNanite]\nRibbonProbe=" << value << "\nRibbonProbeGeometry=misttest_1d.nif:4\n";
        config = Config::Load(path);
        REQUIRE(config);
        CHECK(config->ribbonProbe == (value >= 1 && value <= 5 ? static_cast<RibbonProbe>(value) : RibbonProbe::Off));
        CHECK(config->ribbonProbeGeometry == (value == 5 ? "misttest_1d.nif:4" : ""));
    }
    std::ofstream(path) << "[SkyrimNanite]\nRibbonProbe=5\nRibbonProbeGeometry=\n";
    config = Config::Load(path);
    REQUIRE(config);
    CHECK(config->ribbonProbe == RibbonProbe::Off);
}

TEST_CASE("The shipped INI picks settings for the renderer and the build, and the player's choices win") {
    const auto shipped = std::filesystem::path(PROJECT_ROOT) / "package/SKSE/Plugins/SkyrimNanite.ini";
    const auto own = std::filesystem::current_path() / ("skse-own-" + std::to_string(GetCurrentProcessId()) + ".ini");
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() { std::error_code ec; std::filesystem::remove(path, ec); }
    } cleanup{own};
    auto enb = Config::Load(shipped, own, {true, false});
    REQUIRE(enb);
    CHECK(enb->enbLighting);
    CHECK(enb->enbShading);
    CHECK(enb->groundShadows);
    CHECK_FALSE(enb->enableGrassLod);
    CHECK(enb->grassFullDistance == 20000.f);
    CHECK(enb->grassMaxDistance == 47000.f);
    CHECK(enb->grassBrightness == 1.f);
    CHECK(enb->opaqueDetail == 2);
    CHECK(enb->doubleTriangleCapacity);
    CHECK(enb->compactWorkBuffers);
    CHECK((enb->sceneDepthHiZ && enb->terrainShadows && enb->matchImageFog && enb->preserveNativeDepthTies));
    CHECK(enb->menuKey == Hotkey{VK_HOME, false, true, false});
    CHECK(enb->toggleKey == Hotkey{VK_F9, true, true, false});
    CHECK(enb->evenGroundNoise);
    // Nothing that is only tried out ships switched on.
    CHECK_FALSE((enb->nativeLighting || enb->nativeDetail || enb->wideDetail || enb->landSurface || enb->walkTrace));
    const auto plain = Config::Load(shipped, own, {false, true});
    REQUIRE(plain);
    CHECK_FALSE((plain->enbLighting || plain->enbShading || plain->groundShadows || plain->nativeLighting));
    const auto cs = Config::Load(shipped, own, {false, false, true});
    REQUIRE(cs);
    CHECK(cs->nativeLighting);
    CHECK_FALSE((cs->groundShadows || cs->enbShading || cs->enbLighting));
    CHECK_FALSE(Config::Load(shipped, own, {true, false, true})->nativeLighting);
    std::ofstream(own) << "[SkyrimNanite]\nNativeLighting=false\n";
    CHECK_FALSE(Config::Load(shipped, own, {false, false, true})->nativeLighting);
    CHECK(plain->enableGrassLod);
    CHECK(plain->grassFullDistance == 0.f);
    CHECK(plain->sceneDepthHiZ);
    std::ofstream(own) << "[SkyrimNanite]\nGroundShadows=false\nGrassMaxDistance=20480\nMenuKey=Home\nEvenGroundNoise=false\n";
    const auto chosen = Config::Load(shipped, own, {true, false});
    REQUIRE(chosen);
    CHECK_FALSE(chosen->groundShadows);
    CHECK(chosen->enbLighting);
    CHECK(chosen->grassMaxDistance == 20480.f);
    CHECK(chosen->menuKey == Hotkey{VK_HOME});
    CHECK_FALSE(chosen->evenGroundNoise);
    for (const float brightness : {0.25f, 0.5f, 1.5f, 2.f}) {
        std::ofstream(own) << "[SkyrimNanite]\nGrassBrightness=" << brightness << '\n';
        const auto adjusted = Config::Load(shipped, own, {true, false});
        REQUIRE(adjusted);
        CHECK(adjusted->grassBrightness == brightness);
    }
    std::ofstream(own) << "[SkyrimNanite]\nSoftwareRaster=true\nGrassBrightness=1.35\n"
                          "DebugSplit=.42\nDebugSplitFeatherPx=300\nDebugSplitSweep=true\n";
    const auto combined = Config::Load(shipped, own, {true, false});
    REQUIRE(combined);
    CHECK(combined->debugMode == 0); // Selecting a debug view is still session only.
    CHECK(combined->softwareRaster);
    CHECK(combined->grassBrightness == 1.35f);
    CHECK(combined->debugSplit == .42f);
    CHECK(combined->debugSplitFeatherPx == 300.f);
    CHECK(combined->debugSplitSweep);
    // Undo my changes saves an empty user INI, then reads the shipped settings again.
    std::ofstream(own).close();
    const auto reset = Config::Load(shipped, own, {true, false});
    REQUIRE(reset);
    CHECK(reset->grassBrightness == 1.f);
    CHECK_FALSE(reset->softwareRaster);
    CHECK(reset->debugSplit == 0.f);
    CHECK(reset->debugSplitFeatherPx == 0.f);
    CHECK_FALSE(reset->debugSplitSweep);
    CHECK(reset->BenchmarkPreset() == enb->BenchmarkPreset());
}

TEST_CASE("SkyrimNanite_Custom.ini wins over the shipped INI, and the panel's choices win over both", "[config]") {
    namespace fs = std::filesystem;
    struct Folder {
        fs::path path = fs::current_path() / ("custom-ini-" + std::to_string(GetCurrentProcessId()));
        ~Folder() { std::error_code ec; fs::remove_all(path, ec); }
    } folder;
    const auto text = [](const fs::path& file) {
        std::ifstream in(file, std::ios::binary);
        return std::string{std::istreambuf_iterator<char>(in), {}};
    };
    const auto shipped = fs::path(PROJECT_ROOT) / "package/SKSE/Plugins/SkyrimNanite.ini";
    CHECK(CustomIni(L"D:/Data/SKSE/Plugins/SkyrimNanite.ini") == L"D:/Data/SKSE/Plugins/SkyrimNanite_Custom.ini");
    CHECK(CustomIni({}).empty());
    CHECK_FALSE(fs::exists(CustomIni(shipped))); // A release with this file would replace the user's.

    const auto ini = folder.path / "Data/SkyrimNanite.ini", custom = CustomIni(ini);
    const auto own = folder.path / "user/profile.ini"; // Nobody has made this folder yet.
    fs::create_directories(ini.parent_path());
    fs::copy_file(shipped, ini);
    const auto load = [&] {
        auto config = Config::Load(ini, own, {.enb = true});
        REQUIRE(config);
        return *config;
    };
    const auto before = load();
    CHECK(before.grassBrightness == 1.f);
    CHECK(before.groundShadows);

    const std::string mine = "; my values\r\n[SkyrimNanite]\r\nGrassBrightness=1.4\r\nGroundShadows=false\r\nToggleKey=Ctrl+F6\r\n"
                             "GrassMaxDistance=auto\r\n[Cache]\r\nCachePath=D:\\Mine\r\n";
    std::ofstream(custom, std::ios::binary) << mine;
    auto config = load();
    CHECK(config.grassBrightness == 1.4f);
    CHECK_FALSE(config.groundShadows);
    CHECK(config.toggleKey == Hotkey{VK_F6, true, false, false});
    CHECK(config.grassMaxDistance == 47000.f); // auto means the same in every file.
    CHECK(config.enbLighting);                 // Not in the file, so as shipped.
    CHECK(config.menuKey == before.menuKey);

    // Saving from the panel. An update may replace the first file, and the second is the user's alone.
    const std::vector<Config::Change> first{{"SkyrimNanite", "GrassBrightness", "0.80"}, {"Cache", "Detail", "high"}};
    REQUIRE(Config::Save(own, first));
    CHECK(load().grassBrightness == .8f);
    CHECK_FALSE(load().groundShadows);
    const std::vector<Config::Change> second{{"SkyrimNanite", "GroundShadows", "true"}};
    REQUIRE(Config::Save(own, second));
    CHECK(load().groundShadows);
    CHECK(load().grassBrightness == .8f); // Earlier choices stay.
    CHECK(text(custom) == mine);
    CHECK(text(ini) == text(shipped));
    const std::vector<Config::Change> back{{"SkyrimNanite", "GrassBrightness", ""}};
    REQUIRE(Config::Save(own, back));
    CHECK(load().grassBrightness == 1.4f);

    // Undo my changes goes back to the user's file, not past it.
    REQUIRE(Config::Save(own, {}, true));
    config = load();
    CHECK(config.grassBrightness == 1.4f);
    CHECK_FALSE(config.groundShadows);
    CHECK(text(custom) == mine);
    // It does not stand in for a missing INI.
    fs::remove(ini);
    CHECK_FALSE(Config::Load(ini, own));
    fs::copy_file(shipped, ini);
    fs::remove(custom);
    CHECK(load().BenchmarkPreset() == before.BenchmarkPreset());
}

TEST_CASE("Two keys open the settings, and the second gives way to an older one", "[config]") {
    const auto path = std::filesystem::current_path() / ("menu-keys-" + std::to_string(GetCurrentProcessId()) + ".ini");
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() { std::error_code ec; std::filesystem::remove(path, ec); }
    } cleanup{path};
    const auto load = [&](std::string_view keys) {
        std::ofstream(path) << "[SkyrimNanite]\n" << keys;
        auto config = Config::Load(path);
        REQUIRE(config);
        return *config;
    };
    const Hotkey home{VK_HOME, false, true, false}, compact{'N', true, true, false};
    for (const auto& c : {Config{}, load(""), *Config::Load(std::filesystem::path(PROJECT_ROOT) / "package/SKSE/Plugins/SkyrimNanite.ini")}) {
        CHECK(c.menuKey == home);
        CHECK(c.compactMenuKey == compact);
        CHECK(c.MenuKeys() == "Shift+Home or Ctrl+Shift+N");
    }
    CHECK(load("CompactMenuKey=Alt+Shift+P\n").compactMenuKey == Hotkey{'P', false, true, true});
    CHECK(load("CompactMenuKey=nonsense\n").compactMenuKey == compact);
    CHECK(load("CompactMenuKey=none\n").MenuKeys() == "Shift+Home");
    CHECK(load("MenuKey=none\n").MenuKeys() == "Ctrl+Shift+N");
    CHECK(load("MenuKey=none\nCompactMenuKey=none\n").MenuKeys().empty());
    // Someone may have these keys in use since before there was a second one.
    CHECK(load("MenuKey=Ctrl+Shift+N\n").MenuKeys() == "Ctrl+Shift+N");
    const auto taken = load("ToggleKey=Ctrl+Shift+N\n");
    CHECK(taken.toggleKey == compact);
    CHECK(taken.compactMenuKey == Hotkey{});

    // A keyboard with these keys down.
    std::vector<int> keys;
    const auto down = [&](int key) { return std::ranges::find(keys, key) != keys.end(); };
    bool homeHeld{}, compactHeld{};
    const auto press = [&](std::vector<int> now) {
        keys = std::move(now);
        const bool first = home.Pressed(down, homeHeld), second = compact.Pressed(down, compactHeld);
        return std::pair{first, second};
    };
    using Result = std::pair<bool, bool>;
    CHECK(press({VK_SHIFT, VK_HOME}) == Result{true, false});
    CHECK(press({VK_SHIFT, VK_HOME}) == Result{false, false}); // Once for each press.
    CHECK(press({VK_SHIFT}) == Result{false, false});
    CHECK(press({VK_SHIFT, VK_HOME}) == Result{true, false});
    CHECK(press({}) == Result{false, false});
    CHECK(press({VK_CONTROL, VK_SHIFT}) == Result{false, false});
    CHECK(press({VK_CONTROL, VK_SHIFT, 'N'}) == Result{false, true});
    CHECK(press({}) == Result{false, false});
    // Other modifiers belong to other mods. Adding the right ones later is no new press.
    for (const auto& other : std::vector<std::vector<int>>{{'N'}, {VK_SHIFT, 'N'}, {VK_CONTROL, 'N'}, {VK_CONTROL, VK_SHIFT, VK_MENU, 'N'},
                                                           {VK_HOME}, {VK_CONTROL, VK_SHIFT, VK_HOME}, {VK_SHIFT, VK_MENU, VK_HOME}}) {
        CHECK(press(other) == Result{false, false});
        CHECK(press({VK_CONTROL, VK_SHIFT, other.back()}) == Result{false, false});
        CHECK(press({}) == Result{false, false});
    }
    bool held{};
    keys = {0};
    CHECK_FALSE(Hotkey{}.Pressed(down, held)); // A key that is switched off.
}

TEST_CASE("Hotkeys are read as they are written") {
    CHECK(Hotkey::Parse("Shift+F10") == Hotkey{VK_F10, false, true, false});
    CHECK(Hotkey::Parse(" ctrl + alt + n ") == Hotkey{'N', true, false, true});
    CHECK(Hotkey::Parse("Insert") == Hotkey{VK_INSERT});
    CHECK(Hotkey::Parse("none") == Hotkey{});
    for (const auto* wrong : {"", "Shift", "F25", "F0", "F1x", "Shift+Q+W", "Escape"}) CHECK_FALSE(Hotkey::Parse(wrong));
    for (const auto* text : {"Shift+F10", "Ctrl+Shift+Alt+F24", "Home", "7", "none"}) CHECK(Hotkey::Parse(text)->Text() == text);
}

TEST_CASE("Unicode runtime caches reject broken diffuse data and skip old flight placements", "[atlas][birds]") {
    namespace fs = std::filesystem;
    using namespace snan;
    const auto temp = fs::current_path() / ("cache-test-" + std::to_string(GetCurrentProcessId()));
    REQUIRE(fs::create_directory(temp));
    struct Cleanup {
        fs::path path;
        ~Cleanup() { std::error_code ec; fs::remove_all(path, ec); }
    } cleanup{temp};
    const auto cache = temp / L"François-Игрок-遊戲";
    const auto dir = cache / "0000003C";
    REQUIRE(fs::create_directories(dir));
    const auto data = temp / "Data";
    REQUIRE(fs::create_directories(data / "meshes/crow"));
    const auto nif = fs::path(PROJECT_ROOT) / "third_party/nifly/tests/input/TestNifFile_Static_SE.nif";
    fs::copy_file(nif, data / "meshes/rock.nif");
    fs::copy_file(nif, data / "meshes/crow/flyingcrow.nif");
    world::VirtualFileSystem vfs;
    vfs.MountLooseRoot(data);
    world::ScannedWorldspace scan;
    scan.worldspaceFormId = 60;
    scan.meshes = {{"meshes\\rock.nif"}, {"meshes\\crow\\flyingcrow.nif", world::FormType::MovableStatic}};
    scan.instances = {{1, 101, 0, 60}, {2, 102, 1, 60}};
    scan.instances.back().type = world::FormType::MovableStatic;
    world::SaveSwldFile(dir / "world.swld", scan);
    pipeline::WorldCookManifest manifest;
    pipeline::CookWorld(scan, vfs, dir, {}, manifest);
    fs::copy_file(dir / "tamriel.sman", dir / "world.sman");
    REQUIRE_FALSE(manifest.diffusePaths.empty());
    auto backend = std::make_unique<NaniteRuntimeBackend>(data);
    backend->UseCache(cache, {});
    const auto diffuse = dir / "diffuse.satl";
    viewer::RealTamrielLoadOptions options;
    options.runtimeWorldspace = 60;
    viewer::Scene scene;
    std::string error;
    const auto load = [&] {
        error.clear();
        return viewer::BuildRealTamrielScene(dir / "world.swld", dir / "world.sman", diffuse, scene, nullptr, &error, options);
    };
    const auto rejected = [&] {
        REQUIRE_FALSE(load());
        CHECK(error.contains("diffuse.satl"));
    };
    CHECK_FALSE(backend->HasWorld(60));
    rejected();
    std::ofstream(diffuse, std::ios::binary).close();
    CHECK_FALSE(backend->HasWorld(60));
    rejected();
    pipeline::SnanTextureAtlas atlas;
    atlas.sliceSize = 1;
    atlas.paths = {""};
    atlas.pixels.resize(4, 255);
    atlas.Save(diffuse);
    rejected();
    atlas.paths.push_back("textures\\unrelated.dds");
    atlas.pixels.resize(8, 125);
    atlas.Save(diffuse);
    rejected();
    atlas.paths.back() = manifest.diffusePaths.front();
    atlas.Save(diffuse);
    REQUIRE(backend->HasWorld(60));
    for (bool disk : {false, true}) {
        options.diskBackedGeometry = disk;
        INFO(error);
        REQUIRE(load());
        REQUIRE(scene.instances.size() == 1);
        REQUIRE(scene.assetNames.size() == 1);
        CHECK(scene.assetNames.front() == "meshes\\rock.nif");
        CHECK(scene.texturedMaterials > 0);
    }
    fs::resize_file(diffuse, fs::file_size(diffuse) - 1);
    rejected();
    CHECK(error.contains("payload length"));
}

TEST_CASE("ENB live toggle gates SDK time reads and per-frame settings without changing preferences", "[ambient][enb]") {
    static unsigned reads;
    reads = 0;
    const auto time = +[](long slot) -> long {
        ++reads;
        return std::bit_cast<long>(slot == 14 ? 1.f : 0.f);
    };
    const auto on = +[](const char* file, const char* section, const char* name, EnbFrame::Parameter* out) {
        *out = {{1}, 4, 4};
        return std::string_view(file) == "enbseries.ini" && std::string_view(section) == "GLOBAL" &&
               std::string_view(name) == "UseEffect";
    };
    const auto off = +[](const char*, const char*, const char*, EnbFrame::Parameter* out) {
        *out = {{0}, 4, 4};
        return true;
    };
    const auto invalid = +[](const char*, const char*, const char*, EnbFrame::Parameter* out) {
        *out = {{1}, 4, 1};
        return true;
    };
    const auto unavailable = +[](const char*, const char*, const char*, EnbFrame::Parameter*) { return false; };
    Config prefs;
    prefs.enbLighting = prefs.enbShading = prefs.groundShadows = true;
    for (const auto probe : {on, off, invalid, unavailable, EnbFrame::GetParameter{}, on}) {
        const auto before = reads;
        const auto sample = EnbFrame::Read(probe, time);
        const bool enabled = probe == on;
        CHECK(sample.active == enabled);
        CHECK(sample.weights[2] == (enabled ? 1.f : 0.f));
        CHECK(reads == before + (enabled ? 6u : 0u));
        SkyrimFrameSnapshot f;
        f.settings = prefs;
        f.settings.ApplyEnbAvailability(sample.active);
        CHECK(f.settings.enbLighting == enabled);
        CHECK(f.settings.enbShading == enabled);
        f.settings.sceneDepthHiZ = true;
        f.screenShadow = f.screenOcclusion = 1.f;
        const auto params = NaniteRuntimeBackend::MakeRenderParams(f, false);
        CHECK(params.groundShadows == enabled);
        CHECK_FALSE(params.sceneDepthHiZ);
        CHECK(params.screenShadow == 0.f);
        CHECK(params.screenOcclusion == 0.f);
    }
    CHECK(EnbFrame::Read(on, nullptr).active); // Ground shadows only.
    CHECK(reads == 12);
}

TEST_CASE("Saved ENB controls are gated after removal and independent on reload", "[ambient][enb]") {
    const auto shipped = std::filesystem::path(PROJECT_ROOT) / "package/SKSE/Plugins/SkyrimNanite.ini";
    const auto own = std::filesystem::current_path() / ("enb-toggle-" + std::to_string(GetCurrentProcessId()) + ".ini");
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() { std::error_code ec; std::filesystem::remove(path, ec); }
    } cleanup{own};
    for (const auto bits : {7, 6, 5, 3, 0, 7}) {
        std::ofstream(own) << "[SkyrimNanite]\nENBLighting=" << bool(bits & 1)
                           << "\nENBShading=" << bool(bits & 2) << "\nGroundShadows=" << bool(bits & 4) << "\n";
        auto plain = Config::Load(shipped, own, {});
        REQUIRE(plain);
        CHECK_FALSE((plain->enbLighting || plain->enbShading || plain->groundShadows));
        auto enb = Config::Load(shipped, own, {.enb = true});
        REQUIRE(enb);
        CHECK(enb->enbLighting == bool(bits & 1));
        CHECK(enb->enbShading == ((bits & 3) == 3));
        CHECK(enb->groundShadows == bool(bits & 4));
    }
}

TEST_CASE("Only complete ENB exterior settings and valid time weights change lighting", "[ambient]") {
    auto path = std::filesystem::current_path() / ("atmosphere-" + std::to_string(GetCurrentProcessId()) + ".ini");
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() { std::error_code ec; std::filesystem::remove(path, ec); }
    } cleanup{path};
    auto write = [&](bool enabled, bool global, std::string_view last) {
        std::ofstream out(path);
        out << "[GLOBAL]\nUseEffect=" << enabled << "\n[ENVIRONMENT]\nIgnoreWeatherSystem=" << global << '\n';
        int i = 0;
        for (auto time : {"Dawn", "Sunrise", "Day", "Sunset", "Dusk", "Night"}) {
            out << "AmbientLightingIntensity" << time << "=" << i++ * .125 << '\n'
                << "DirectLightingIntensity" << time << "=0.75\n"
                << "FogColorMultiplier" << time << "=0.5\n";
            if (i != 6 || !last.empty())
                out << "FogCurveMultiplier" << time << '=' << (i == 6 ? last : "1.5") << '\n';
        }
    };
    CHECK_FALSE(ExteriorPreset::Load(path));
    write(false, true, "1");
    CHECK_FALSE(ExteriorPreset::Load(path));
    write(true, false, "1");
    CHECK_FALSE(ExteriorPreset::Load(path));
    for (const auto* invalid : {"", "oops", "-1", "nan", "inf", "9"}) {
        write(true, true, invalid);
        CHECK_FALSE(ExteriorPreset::Load(path));
    }
    write(true, true, "1.25");
    auto preset = ExteriorPreset::Load(path);
    REQUIRE(preset);
    CHECK_FALSE(preset->shading.shadows);
    CHECK(preset->shading.occlusion == 0.f);
    const auto shading = [&](const char* extra) {
        write(true, true, "1.25");
        std::ofstream(path, std::ios::app) << extra;
        const auto loaded = ExteriorPreset::Load(path);
        REQUIRE(loaded);
        return loaded->shading;
    };
    CHECK(shading("[EFFECT]\nEnableDetailedShadow=true\n").shadows);
    CHECK(shading("[EFFECT]\nEnableDistantShadow=true\n").shadows);
    CHECK(shading("[SSAO_SSIL]\nAOAmount=1.5\n").occlusion == 0.f);
    CHECK(shading("[EFFECT]\nEnableAmbientOcclusion=true\n[SSAO_SSIL]\nAOAmount=1.5\nAOIntensity=0.5\n").occlusion == .75f);
    CHECK(shading("[EFFECT]\nEnableAmbientOcclusion=true\n[SSAO_SSIL]\nAOAmount=9\n").occlusion == 2.f);
    CHECK(shading("[SKYLIGHTING]\nAmbientMinLevelDay=0.5\n").skyCover == 0.f);
    CHECK(shading("[EFFECT]\nEnableSkylighting=true\n[SKYLIGHTING]\nAmbientMinLevelDay=0.5\n").skyCover == .5f);
    CHECK(shading("[EFFECT]\nEnableSkylighting=true\n").skyCover == 0.f);
    CHECK_FALSE(preset->Sample({}));
    CHECK_FALSE(preset->Sample({0, 0, .8f, 0, 0, 0}));
    CHECK_FALSE(preset->Sample({0, 0, 1.5f, -.5f, 0, 0}));
    CHECK_FALSE(preset->Sample({0, 0, 1, 0, std::numeric_limits<float>::quiet_NaN(), 0}));
    const auto light = preset->Sample({0, 0, .5f, .5f, 0, 0});
    REQUIRE(light);
    SkyrimFrameSnapshot f;
    f.sunColor = {1, .5f, .25f};
    f.sunAmbient = {1, 1, 1};
    f.directionalAmbient[2][1] = {1, 1, 1};
    f.directionalAmbientTransform[1] = {-1, 0, .5f, .5f};
    f.fogNearColor = f.fogFarColor = {1, 1, .25f};
    f.fogPower = f.fogClamp = .5f;
    light->Apply(f);
    CHECK(f.sunColor.x == .75f);
    CHECK(f.sunAmbient.x == .3125f);
    CHECK(f.directionalAmbient[2][1].x == .3125f);
    CHECK(f.directionalAmbientTransform[1].x == -.3125f);
    CHECK(f.directionalAmbientTransform[1].w == .15625f);
    CHECK(f.fogNearColor.z == .125f);
    CHECK(f.fogFarColor.x == .5f);
    CHECK(f.fogClamp == .5f);
    CHECK(f.fogPower == .75f);
    CHECK_FALSE(light->HasImageFog()); // Extra controls are optional for legacy lighting.

    CHECK_FALSE(light->HasDirectColor());
    const auto sunlight = [&](const char* tint, const char* weight, const char* amount, const char* strength) {
        write(true, true, "1.25");
        std::ofstream out(path, std::ios::app);
        out << "DirectLightingColorFilterHDRWeighting=" << weight << '\n';
        int index = 0;
        for (auto time : {"Dawn", "Sunrise", "Day", "Sunset", "Dusk", "Night"}) {
            ++index;
            out << "DirectLightingColorFilter" << time << '=' << (index == 1 ? "0,0,0" : tint) << '\n'
                << "DirectLightingColorFilterAmount" << time << '=' << (index == 6 ? amount : "0") << '\n'
                << "DirectLightingDesaturation" << time << '=' << (index == 6 ? strength : ".5") << '\n'
                << "DirectLightingCurve" << time << '=' << (index == 1 ? ".95" : "1") << '\n';
        }
        out.close();
        const auto candidate = ExteriorPreset::Load(path);
        REQUIRE(candidate);
        auto sample = candidate->Sample({.5f, .5f, 0.f, 0.f, 0.f, 0.f});
        REQUIRE(sample);
        return *sample;
    };
    for (const char* tint : {"", "1,1,1?", "1,1,1.1", "0,0,inf", "0,0,nan"})
        CHECK_FALSE(sunlight(tint, "false", "0", ".25").HasDirectColor());
    CHECK_FALSE(sunlight("1,1,1", "true", "0", "0").HasDirectColor());
    CHECK_FALSE(sunlight("1,1,1", "false", ".1", "0").HasDirectColor());
    CHECK_FALSE(sunlight("1,1,1", "false", "0", "-1").HasDirectColor());
    const auto direct = sunlight("1,.5,0", "false", "0", ".25");
    REQUIRE(direct.HasDirectColor());
    CHECK_FALSE(direct.HasImageFog());
    CHECK(direct.desaturation == .25f);
    CHECK(direct.directFilter == std::array<float, 3>{1.f, .75f, .5f});
    SkyrimFrameSnapshot sun{};
    sun.sunColor = {4.f, 2.f, 0.f};
    sun.sunAmbient = {1.f, 2.f, 3.f};
    direct.Apply(sun);
    CHECK(sun.sunColor.x == 2.625f);
    CHECK(sun.sunColor.y == 1.125f);
    CHECK(sun.sunColor.z == .1875f);
    CHECK(sun.sunAmbient.x == direct.ambient);

    const auto image = [&](const char* tint, const char* weight, const char* amount) {
        write(true, true, "1.25");
        std::ofstream out(path, std::ios::app);
        out << "FogColorFilterHDRWeighting=" << weight << '\n';
        int index = 0;
        for (auto time : {"Dawn", "Sunrise", "Day", "Sunset", "Dusk", "Night"}) {
            ++index;
            out << "FogColorFilter" << time << '=' << (index == 6 ? tint : "1.0, 1, 0.0") << '\n'
                << "FogColorFilterAmount" << time << "=0.1\n"
                << "FogAmountMultiplier" << time << '=' << (index == 6 ? amount : "1") << '\n'
                << "FogColorCurve" << time << "=1.5\n";
        }
        out << "[EFFECT]\nEnableSkylighting=true\nEnableImageBasedLighting=true\n";
        out.close();
        const auto candidate = ExteriorPreset::Load(path);
        REQUIRE(candidate);
        const auto sample = candidate->Sample({0, 0, 0, 0, .5f, .5f});
        REQUIRE(sample);
        return *sample;
    };
    for (const char* tint : {"", "1,2", "1,1,1x", "-.1,0,0", "0,0,nan", "1,1,1,0", "0,,0", "1,1,1.01"})
        CHECK_FALSE(image(tint, "false", "1").HasImageFog());
    CHECK_FALSE(image("0,0,1", "true", "1").HasImageFog());
    CHECK_FALSE(image("0,0,1", "false", "nan").HasImageFog());
    CHECK_FALSE(image("0,0,1", "false", "0").HasImageFog());
    auto sample = image("0, 0.5, 1", "false", ".5");
    REQUIRE(sample.HasImageFog());
    CHECK(sample.filter[0] == .5f);
    CHECK(sample.filter[1] == .75f);
    CHECK(sample.filter[2] == .5f);
    CHECK(sample.fogAmount == .75f);
}

TEST_CASE("Exterior neutral fog preserves raw data on fallback and matches the composite normal sign", "[fog]") {
    struct Fog {
        DirectX::XMFLOAT4 nearColorDistance{0, 0, 0, 100};
        DirectX::XMFLOAT4 farColorDistance{1, 1, 1, 9000};
        DirectX::XMFLOAT4 curve{.5f, .8f, 1.00004f, 15.f}, sunViewAmount{}, sunColor{}, ambientBase{};
    };
    ExteriorLighting light{.5f, .75f, .5f, 1.5f, .75f, 2.f, .5f, {.5f, 1.f, .5f}};
    SkyrimFrameSnapshot f{};
    f.sunDir = {0, 0, -1};
    f.sunColor = {1, 1, 1};
    f.viewMat._11 = f.viewMat._22 = f.viewMat._33 = f.viewMat._44 = 1.f;
    f.viewProjMat._34 = 1.f;
    f.directionalAmbientTransform[0].w = .25f;
    light.Apply(f);
    Fog raw;
    REQUIRE(light.PrepareImageFog(f, raw));
    CHECK(raw.sunViewAmount.z == -1.f);
    CHECK(raw.sunViewAmount.w == .75f);
    CHECK(raw.sunColor.x == .75f);
    CHECK(raw.ambientBase.x == .125f);
    CHECK(raw.nearColorDistance.x == .03125f);
    CHECK(raw.farColorDistance.y == .5f);
    CHECK(raw.nearColorDistance.w == 100.f);
    CHECK(raw.farColorDistance.w == 9000.f);
    CHECK(raw.curve.x == .75f);
    CHECK(raw.curve.y == .8f);
    CHECK(raw.curve.w == 15.f);
    CHECK_FALSE(light.PrepareImageFog(f, raw)); // Never apply the transfer twice.
    f.viewProjMat._34 = -1.f;
    Fog rh;
    REQUIRE(light.PrepareImageFog(f, rh));
    CHECK(rh.sunViewAmount.z == 1.f);
    Fog opaque;
    opaque.curve.y = 1.f;
    CHECK_FALSE(light.PrepareImageFog(f, opaque));
    CHECK(opaque.nearColorDistance.x == 0.f);
    CHECK(opaque.sunViewAmount.w == 0.f);
    Fog bad;
    f.sunDir = {};
    CHECK_FALSE(light.PrepareImageFog(f, bad));
    CHECK(bad.farColorDistance.x == 1.f);
    f.sunDir = {0, 0, 1};
    bad.farColorDistance.z = std::numeric_limits<float>::quiet_NaN();
    CHECK_FALSE(light.PrepareImageFog(f, bad));
    CHECK(bad.nearColorDistance.x == 0.f);
    CHECK(bad.sunViewAmount.w == 0.f);
}

TEST_CASE("Exterior mask packs signed cells in GPU word order") {
    ActiveCellMask m;
    static_assert(sizeof(m.cellVisibleBitmask) == 8192);
    m.Reset(42, -2048, 6144, 5);
    m.Exclude(-128, -128);
    m.Exclude(-97, -128);
    m.Exclude(-96, -128);
    m.Exclude(127, 127);
    m.Exclude(127, 127);
    m.Exclude(128, 127);
    m.Exclude(INT_MIN, INT_MAX);
    CHECK(m.cellVisibleBitmask.front() == 0x7ffffffeu);
    CHECK(m.cellVisibleBitmask[1] == 0xfffffffeu);
    CHECK(m.cellVisibleBitmask.back() == 0x7fffffffu);
    CHECK(m.excludedCount == 4);
    CHECK(m.IsVisible(-129, 0));
    CHECK_FALSE(m.IsVisible(127, 127));
    CHECK(m.gridCenterX == -2048);
    CHECK(m.gridCenterY == 6144);
    CHECK(m.loadedHalfExtentUnits == 10240);
    m.Reset(43);
    CHECK(m.worldspaceFormId == 43);
    CHECK(m.IsVisible(127, 127));
    CHECK(m.excludedCount == 0);
}

TEST_CASE("Clip projection uses each frame's camera origin and row-vector matrix") {
    SkyrimFrameSnapshot frame;
    frame.posAdjust = {1024, 0, -2};
    frame.prevPosAdjust = {1023, 0, -2};
    DirectX::XMStoreFloat4x4(&frame.viewProjUnjittered, DirectX::XMMatrixScaling(2, 3, 4));
    DirectX::XMStoreFloat4x4(&frame.prevViewProjUnjittered, DirectX::XMMatrixTranslation(1, 2, 3));
    auto clip = frame.WorldToClip({1025, 3, 0});
    CHECK(clip.x == 2);
    CHECK(clip.y == 9);
    CHECK(clip.z == 8);
    CHECK(clip.w == 1);
    clip = frame.WorldToClip({1025, 3, 0}, true);
    CHECK(clip.x == 3);
    CHECK(clip.y == 5);
    CHECK(clip.z == 5);
}

namespace {
template <class T> ULONG References(T* object) {
    object->AddRef();
    return object->Release();
}

ComPtr<ID3DBlob> Compile(const char* source, const char* target) {
    ComPtr<ID3DBlob> code;
    REQUIRE(
        SUCCEEDED(D3DCompile(source, strlen(source), nullptr, nullptr, nullptr, "main", target, 0, 0, &code, nullptr)));
    return code;
}
} // namespace
namespace {
void ExerciseContext(const ComPtr<ID3D11Device>& dev, const ComPtr<ID3D11DeviceContext>& ctx) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = td.Height = 16;
    td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11UnorderedAccessView> uav;
    REQUIRE(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &tex)));
    REQUIRE(SUCCEEDED(dev->CreateRenderTargetView(tex.Get(), nullptr, &rtv)));
    const auto surface = GameSurface::Inspect(rtv.Get(), tex.Get());
    CHECK(surface.Contains({0, 0, 16, 16, 0, 1}));
    CHECK(surface.Contains({0, 0, 12, 12, 0, 1}));
    CHECK_FALSE(surface.Contains({0, 0, 17, 16, 0, 1}));
    CHECK_FALSE(surface.Contains({0, 0, std::numeric_limits<float>::quiet_NaN(), 16, 0, 1}));
    CHECK_FALSE(surface.Matches(GameSurface::Inspect(rtv.Get(), nullptr)));
    CHECK_FALSE(surface.Matches(GameSurface::Inspect(static_cast<ID3D11RenderTargetView*>(nullptr), tex.Get())));
    REQUIRE(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, tex.ReleaseAndGetAddressOf())));
    REQUIRE(SUCCEEDED(dev->CreateShaderResourceView(tex.Get(), nullptr, &srv)));
    // The old RTV has the right dimensions but belongs to a replaced target.
    CHECK_FALSE(surface.Matches(GameSurface::Inspect(rtv.Get(), tex.Get())));
    CHECK(surface.Matches(GameSurface::Inspect(srv.Get(), tex.Get())));
    REQUIRE(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, tex.ReleaseAndGetAddressOf())));
    REQUIRE(SUCCEEDED(dev->CreateUnorderedAccessView(tex.Get(), nullptr, &uav)));
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    td.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    REQUIRE(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, tex.ReleaseAndGetAddressOf())));
    ComPtr<ID3D11DepthStencilView> dsv;
    REQUIRE(SUCCEEDED(dev->CreateDepthStencilView(tex.Get(), nullptr, &dsv)));
    CHECK(surface.Matches(GameSurface::Inspect(dsv.Get(), tex.Get())));
    CHECK_FALSE(surface.Matches(GameSurface::Inspect(srv.Get(), tex.Get())));
    D3D11_DEPTH_STENCIL_VIEW_DESC readOnly{};
    dsv->GetDesc(&readOnly);
    readOnly.Flags = D3D11_DSV_READ_ONLY_DEPTH;
    ComPtr<ID3D11DepthStencilView> protectedDepth;
    REQUIRE(SUCCEEDED(dev->CreateDepthStencilView(tex.Get(), &readOnly, &protectedDepth)));
    CHECK_FALSE(surface.Matches(GameSurface::Inspect(protectedDepth.Get(), tex.Get())));
    td.Width = 8;
    ComPtr<ID3D11Texture2D> smallerTexture;
    ComPtr<ID3D11DepthStencilView> smallDepth;
    REQUIRE(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &smallerTexture)));
    REQUIRE(SUCCEEDED(dev->CreateDepthStencilView(smallerTexture.Get(), nullptr, &smallDepth)));
    CHECK_FALSE(surface.Matches(GameSurface::Inspect(smallDepth.Get(), smallerTexture.Get())));

    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = 64;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    ComPtr<ID3D11Buffer> cb, vb;
    REQUIRE(SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &cb)));
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER;
    REQUIRE(SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &vb)));
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    ComPtr<ID3D11SamplerState> sampler;
    REQUIRE(SUCCEEDED(dev->CreateSamplerState(&sd, &sampler)));
    auto bytecode = Compile("[numthreads(1,1,1)] void main() {}", "cs_5_0");
    ComPtr<ID3D11ComputeShader> cs;
    REQUIRE(SUCCEEDED(dev->CreateComputeShader(bytecode->GetBufferPointer(), bytecode->GetBufferSize(), nullptr, &cs)));
    auto vsCode = Compile("float4 main(float4 pos:POSITION):SV_POSITION {return pos;}", "vs_5_0");
    auto psCode = Compile("float4 main():SV_TARGET {return 1;}", "ps_5_0");
    auto gsCode = Compile("struct V {float4 p:SV_POSITION;}; [maxvertexcount(1)] "
                          "void main(point V v[1], inout PointStream<V> s) {s.Append(v[0]);}",
                          "gs_5_0");
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11GeometryShader> gs;
    ComPtr<ID3D11InputLayout> layout;
    REQUIRE(SUCCEEDED(dev->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs)));
    REQUIRE(SUCCEEDED(dev->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &ps)));
    REQUIRE(SUCCEEDED(dev->CreateGeometryShader(gsCode->GetBufferPointer(), gsCode->GetBufferSize(), nullptr, &gs)));
    D3D11_INPUT_ELEMENT_DESC element{"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA,
                                     0};
    REQUIRE(
        SUCCEEDED(dev->CreateInputLayout(&element, 1, vsCode->GetBufferPointer(), vsCode->GetBufferSize(), &layout)));
    ctx->VSSetShader(vs.Get(), nullptr, 0);
    ctx->PSSetShader(ps.Get(), nullptr, 0);
    ctx->GSSetShader(gs.Get(), nullptr, 0);
    ctx->IASetInputLayout(layout.Get());
    ID3D11RenderTargetView* targets[8]{};
    targets[7] = rtv.Get();
    ctx->OMSetRenderTargets(8, targets, dsv.Get());
    ctx->CSSetUnorderedAccessViews(7, 1, uav.GetAddressOf(), nullptr);
    ctx->PSSetShaderResources(127, 1, srv.GetAddressOf());
    ctx->GSSetSamplers(15, 1, sampler.GetAddressOf());
    ctx->CSSetShader(cs.Get(), nullptr, 0);
    ctx->VSSetConstantBuffers(13, 1, cb.GetAddressOf());
    UINT stride = 16, offset = 4;
    ctx->IASetVertexBuffers(31, 1, vb.GetAddressOf(), &stride, &offset);
    ctx->IASetIndexBuffer(vb.Get(), DXGI_FORMAT_R16_UINT, 2);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP);
    std::array<D3D11_VIEWPORT, 16> vp{};
    std::array<D3D11_RECT, 16> rect{};
    for (unsigned i = 0; i < vp.size(); ++i) {
        vp[i] = {static_cast<float>(i), 2, 13, 14, 0.2f, 0.8f};
        rect[i] = {2, 3, 11, 12 + static_cast<LONG>(i)};
    }
    ctx->RSSetViewports(16, vp.data());
    ctx->RSSetScissorRects(16, rect.data());
    D3D11_RASTERIZER_DESC rasterDesc{};
    rasterDesc.FillMode = D3D11_FILL_WIREFRAME;
    rasterDesc.CullMode = D3D11_CULL_FRONT;
    rasterDesc.ScissorEnable = true;
    ComPtr<ID3D11RasterizerState> raster;
    REQUIRE(SUCCEEDED(dev->CreateRasterizerState(&rasterDesc, &raster)));
    ctx->RSSetState(raster.Get());
    D3D11_BLEND_DESC blendDesc{};
    blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED;
    ComPtr<ID3D11BlendState> blendState;
    REQUIRE(SUCCEEDED(dev->CreateBlendState(&blendDesc, &blendState)));
    D3D11_DEPTH_STENCIL_DESC depthDesc{};
    depthDesc.DepthEnable = true;
    depthDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    depthDesc.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;
    ComPtr<ID3D11DepthStencilState> depthState;
    REQUIRE(SUCCEEDED(dev->CreateDepthStencilState(&depthDesc, &depthState)));
    float blend[4]{0.2f, 0.3f, 0.4f, 1};
    ctx->OMSetBlendState(blendState.Get(), blend, 0x12345678);
    ctx->OMSetDepthStencilState(depthState.Get(), 17);

    auto refs = References(rtv.Get());
    {
        // A geometry shader would swallow the draw, so the lighter guard stays out of the way.
        D3D11DrawGuard refused(ctx.Get());
        CHECK_FALSE(static_cast<bool>(refused));
    }
    ctx->GSSetShader(nullptr, nullptr, 0);
    ctx->PSSetShaderResources(7, 1, srv.GetAddressOf());
    ctx->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
    {
        D3D11DrawGuard guard(ctx.Get());
        REQUIRE(static_cast<bool>(guard));
        const D3D11_VIEWPORT other{0, 0, 4, 4, 0, 1};
        ID3D11ShaderResourceView* none[3]{};
        ID3D11Buffer* noBuffer{};
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
        ctx->OMSetDepthStencilState(nullptr, 0);
        ctx->OMSetBlendState(nullptr, nullptr, ~0u);
        ctx->RSSetViewports(1, &other);
        ctx->RSSetState(nullptr);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(nullptr, nullptr, 0);
        ctx->PSSetShader(nullptr, nullptr, 0);
        ctx->PSSetConstantBuffers(0, 1, &noBuffer);
        ctx->PSSetShaderResources(7, 3, none);
    }
    ComPtr<ID3D11ShaderResourceView> keptSRV;
    ComPtr<ID3D11Buffer> keptBuffer;
    ctx->PSGetShaderResources(7, 1, &keptSRV);
    ctx->PSGetConstantBuffers(0, 1, &keptBuffer);
    CHECK(keptSRV.Get() == srv.Get());
    CHECK(keptBuffer.Get() == cb.Get());
    // The checks below cover the rest for both guards.
    ctx->GSSetShader(gs.Get(), nullptr, 0);
    {
        D3D11PassContext pass;
        REQUIRE(SUCCEEDED(pass.Initialize(dev.Get(), ctx.Get())));
        for (int i = 0; i < 3; ++i) {
            D3D11StateGuard guard(pass);
            REQUIRE(static_cast<bool>(guard));
            D3D11_PRIMITIVE_TOPOLOGY empty;
            ctx->IAGetPrimitiveTopology(&empty);
            CHECK(empty == D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED);
            ctx->ClearState();
            ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        }
    }
    CHECK(References(rtv.Get()) == refs);
    ComPtr<ID3D11DepthStencilView> restoredDepth;
    ID3D11RenderTargetView* restored[8]{};
    ctx->OMGetRenderTargets(8, restored, &restoredDepth);
    CHECK(restored[7] == rtv.Get());
    for (auto* view : restored)
        if (view)
            view->Release();
    CHECK(restoredDepth.Get() == dsv.Get());
    ComPtr<ID3D11ShaderResourceView> readSRV;
    ctx->PSGetShaderResources(127, 1, &readSRV);
    CHECK(readSRV.Get() == srv.Get());
    ComPtr<ID3D11UnorderedAccessView> readUAV;
    ctx->CSGetUnorderedAccessViews(7, 1, &readUAV);
    CHECK(readUAV.Get() == uav.Get());
    ComPtr<ID3D11ComputeShader> readCS;
    ctx->CSGetShader(&readCS, nullptr, nullptr);
    CHECK(readCS.Get() == cs.Get());
    ComPtr<ID3D11SamplerState> readSampler;
    ctx->GSGetSamplers(15, 1, &readSampler);
    CHECK(readSampler.Get() == sampler.Get());
    ComPtr<ID3D11Buffer> readBuffer;
    ctx->VSGetConstantBuffers(13, 1, &readBuffer);
    CHECK(readBuffer.Get() == cb.Get());
    ctx->IAGetVertexBuffers(31, 1, readBuffer.ReleaseAndGetAddressOf(), &stride, &offset);
    CHECK(readBuffer.Get() == vb.Get());
    CHECK(stride == 16);
    CHECK(offset == 4);
    DXGI_FORMAT format;
    ctx->IAGetIndexBuffer(readBuffer.ReleaseAndGetAddressOf(), &format, &offset);
    CHECK(readBuffer.Get() == vb.Get());
    CHECK(format == DXGI_FORMAT_R16_UINT);
    CHECK(offset == 2);
    D3D11_PRIMITIVE_TOPOLOGY topology;
    ctx->IAGetPrimitiveTopology(&topology);
    CHECK(topology == D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP);
    ComPtr<ID3D11VertexShader> readVS;
    ComPtr<ID3D11PixelShader> readPS;
    ComPtr<ID3D11GeometryShader> readGS;
    ComPtr<ID3D11InputLayout> readLayout;
    ctx->VSGetShader(&readVS, nullptr, nullptr);
    ctx->PSGetShader(&readPS, nullptr, nullptr);
    ctx->GSGetShader(&readGS, nullptr, nullptr);
    ctx->IAGetInputLayout(&readLayout);
    CHECK(readVS.Get() == vs.Get());
    CHECK(readPS.Get() == ps.Get());
    CHECK(readGS.Get() == gs.Get());
    CHECK(readLayout.Get() == layout.Get());
    ComPtr<ID3D11RasterizerState> readRaster;
    ctx->RSGetState(&readRaster);
    CHECK(readRaster.Get() == raster.Get());
    UINT count = 16;
    decltype(vp) readVP{};
    ctx->RSGetViewports(&count, readVP.data());
    CHECK(count == 16);
    CHECK(memcmp(&vp, &readVP, sizeof(vp)) == 0);
    decltype(rect) readRect{};
    ctx->RSGetScissorRects(&count, readRect.data());
    CHECK(count == 16);
    CHECK(memcmp(&rect, &readRect, sizeof(rect)) == 0);
    UINT mask{}, stencil{};
    float readBlend[4]{};
    ComPtr<ID3D11BlendState> readBlendState;
    ctx->OMGetBlendState(&readBlendState, readBlend, &mask);
    CHECK(readBlendState.Get() == blendState.Get());
    CHECK(mask == 0x12345678u);
    CHECK(memcmp(blend, readBlend, sizeof(blend)) == 0);
    ComPtr<ID3D11DepthStencilState> readDepthState;
    ctx->OMGetDepthStencilState(&readDepthState, &stencil);
    CHECK(readDepthState.Get() == depthState.Get());
    CHECK(stencil == 17);
    ctx->ClearState();
    ctx->Flush();
}
void TestDevice(D3D_DRIVER_TYPE type) {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    const auto hr = D3D11CreateDevice(nullptr, type, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (type == D3D_DRIVER_TYPE_HARDWARE && hr == DXGI_ERROR_UNSUPPORTED)
        SKIP("No hardware D3D11 adapter on this machine");
    REQUIRE(SUCCEEDED(hr));
    ExerciseContext(dev, ctx);
    ctx.Reset();
    CHECK(dev.Detach()->Release() == 0);
}
} // namespace

TEST_CASE("WARP immediate context restores bindings and releases the device") {
    TestDevice(D3D_DRIVER_TYPE_WARP);
}
TEST_CASE("Hardware immediate context restores bindings and releases the device") {
    TestDevice(D3D_DRIVER_TYPE_HARDWARE);
}

TEST_CASE("Hills keep their shadows while the sun touches the horizon", "[terrain]") {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx)));
    // A ridge 2,000 units high at x = 7 over flat ground, with the sun low in the east.
    snan::world::TerrainHeightfield land{0, 0, 9, 3, std::vector<std::uint16_t>(27, 32768)};
    for (std::size_t y = 0; y < 3; ++y) land.samples[y * 9 + 7] = 33768;
    snan::viewer::TerrainLighting lighting(land, true);
    const auto shadowAtWest = [&](float height) {
        const float n = std::sqrt(1.f - height * height);
        const auto binding = lighting.Prepare(dev.Get(), {n, 0.f, height});
        if (!binding.current) return -1.f;
        ComPtr<ID3D11Resource> texture;
        binding.current->GetResource(&texture);
        D3D11_TEXTURE2D_DESC desc{};
        ComPtr<ID3D11Texture2D> source, copy;
        REQUIRE(SUCCEEDED(texture.As(&source)));
        source->GetDesc(&desc);
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        REQUIRE(SUCCEEDED(dev->CreateTexture2D(&desc, nullptr, &copy)));
        ctx->CopyResource(copy.Get(), source.Get());
        D3D11_MAPPED_SUBRESOURCE map{};
        REQUIRE(SUCCEEDED(ctx->Map(copy.Get(), 0, D3D11_MAP_READ, 0, &map)));
        const float z = (float(static_cast<const std::uint16_t*>(map.pData)[0]) - 32768.f) * 2.f;
        ctx->Unmap(copy.Get(), 0);
        return z;
    };
    const float low = shadowAtWest(.07f);
    CHECK(low > 1800.f);
    CHECK(low < 2000.f);
    CHECK(shadowAtWest(0.f) == low);
    CHECK(shadowAtWest(-.05f) == low);
    CHECK(shadowAtWest(.3f) < low);
    CHECK(shadowAtWest(-.5f) == -1.f); // Well below the horizon there is no sun to shade.
}
TEST_CASE("Exterior transitions count consecutive null frames only outside loading screens") {
    unsigned frames{};
    auto warm = [&](bool hasWorld = false, bool interior = false, bool main = false, bool loading = false) {
        return shadow::KeepExteriorWarm(true, hasWorld, interior, main, loading, frames);
    };
    for (unsigned i = 0; i < 119; ++i)
        REQUIRE(warm());
    CHECK_FALSE(warm());
    CHECK(warm(false, false, false, true));
    CHECK(frames == 0);
    CHECK(warm());
    CHECK_FALSE(warm(true));
    CHECK(frames == 0);
    CHECK_FALSE(warm(false, true, false, true));
    CHECK_FALSE(warm(false, false, true, true));
    CHECK_FALSE(shadow::KeepExteriorWarm(false, false, false, false, true, frames));
}

TEST_CASE("Static shadow registration accepts only stationary allowed references and casters") {
    using R = shadow::ReferenceEligibility;
    R r{shadow::Base::Static, true};
    CHECK(r.Allows(false));
    for (auto field :
         {&R::actor, &R::dynamic, &R::disabled, &R::deleted, &R::destroyed, &R::pendingDelete, &R::unsafeExtra}) {
        r.*field = true;
        CHECK_FALSE(r.Allows(true));
        r.*field = false;
    }
    r.reference = false;
    CHECK_FALSE(r.Allows(true));
    r.reference = true;
    r.base = shadow::Base::Collection;
    CHECK(r.Allows(false));
    r.base = shadow::Base::Tree;
    CHECK_FALSE(r.Allows(false));
    CHECK(r.Allows(true));
    r.base = shadow::Base::Other;
    CHECK_FALSE(r.Allows(true));

    using Collision = shadow::Collision;
    CHECK(shadow::AllowsBranch(false, false, false, Collision::None));
    CHECK(shadow::AllowsBranch(false, false, false, Collision::Fixed));
    CHECK_FALSE(shadow::AllowsBranch(false, false, false, Collision::UnverifiedOrMoving));
    CHECK_FALSE(shadow::AllowsBranch(false, true, false, Collision::Fixed));
    CHECK_FALSE(shadow::AllowsBranch(true, false, false, Collision::None));
    CHECK_FALSE(shadow::AllowsBranch(false, false, true, Collision::None));

    using S = shadow::ShapeEligibility;
    S s{true, true, true};
    CHECK(s.Allows(false));
    for (auto field : {&S::staticTriangles, &S::lighting, &S::castsShadow}) {
        s.*field = false;
        CHECK_FALSE(s.Allows(true));
        s.*field = true;
    }
    s.unsupportedFlags = true;
    CHECK_FALSE(s.Allows(true));
    s.unsupportedFlags = false;
    s.blend = true;
    CHECK_FALSE(s.Allows(true));
    s.test = true;
    CHECK_FALSE(s.Allows(false));
    CHECK(s.Allows(true));
    s.blend = false;
    CHECK_FALSE(s.Allows(false));
    CHECK(s.Allows(true));
}

TEST_CASE("Baked transform rows rotate and scale the center; drift evicts exactly once") {
    shadow::Transform t{{10, 20, 30}, {0, -1, 0, 1, 0, 0, 0, 0, 1}, 2};
    auto instance = shadow::MakeInstance(t, {1, 2, 3, 4});
    CHECK(instance.worldSphere == std::array<float, 4>{6, 22, 36, 8});
    CHECK(instance.worldRow0 == std::array<float, 4>{0, -2, 0, 10});
    for (unsigned component = 0; component < 14; ++component) {
        shadow::Registration entry{t, 42};
        std::uint32_t output{};
        auto current = t;
        current.rotate[0] += 0.0009f;
        CHECK(entry.TrySuppress(true, current, output));
        CHECK(output == UINT32_MAX);
        if (component < 3)
            current.translate[component] += 0.002f;
        else if (component < 12)
            current.rotate[component - 3] += 0.002f;
        else if (component == 12)
            current.scale += 0.002f;
        CHECK_FALSE(entry.TrySuppress(component != 13, current, output));
        CHECK(output == 42);
        CHECK_FALSE(entry.TrySuppress(true, t, output));
        CHECK(output == UINT32_MAX);
    }
}
TEST_CASE("Shadow vertex decoding respects encoded offsets, precision and byte bounds") {
    std::array<std::uint16_t, 8> halves{0, 0, 0xbc00, 0x0001, 0x7bff, 0x7c00, 0x3800, 0xc000};
    auto bytes = std::as_bytes(std::span(halves));
    snan::ShadowVertex v;
    REQUIRE(shadow::DecodeVertex(bytes, 4, false, true, 12, v));
    CHECK(v.x == -1);
    CHECK(v.y == std::ldexp(1.0f, -24));
    CHECK(v.z == 65504);
    CHECK(v.u == .5f);
    CHECK(v.v == -2);
    CHECK_FALSE(shadow::DecodeVertex(bytes.first(15), 4, false, true, 12, v));
    CHECK_FALSE(shadow::DecodeVertex(bytes.first(11), 4, false, false, 0, v));
    halves[2] = 0x7e00;
    CHECK_FALSE(shadow::DecodeVertex(bytes, 4, false, false, 0, v));
    std::array<float, 4> floats{0, 1.25f, -118.5f, 4097.f};
    REQUIRE(shadow::DecodeVertex(std::as_bytes(std::span(floats)), 4, true, false, 0, v));
    CHECK(v.x == 1.25f);
    CHECK(v.y == -118.5f);
    CHECK(v.z == 4097.f);
}

TEST_CASE("NiPlane constant is subtracted on the positive side and normalized with the normal") {
    DirectX::XMFLOAT4 p;
    REQUIRE(shadow::WorldPlane(0, -2, 0, 6, p));
    auto distance = [&](float y) { return p.y * y + p.w; };
    CHECK(distance(-3) == 0);
    CHECK(distance(-4) == 1);
    CHECK(distance(0) == -3);
    CHECK_FALSE(shadow::WorldPlane(0, 0, 0, 2, p));
    CHECK_FALSE(shadow::WorldPlane(0, 1, 0, std::numeric_limits<float>::infinity(), p));
}

TEST_CASE("A thinned grass plant keeps a third of its cards over about the same area", "[grass]") {
    std::vector<snan::SgrsGrassVertex> v;
    std::vector<std::uint32_t> x;
    for (std::uint32_t i = 0; i < 9; ++i) {
        const float a = i * .7f, c = std::cos(a) * 20.f, s = std::sin(a) * 20.f, ox = float(i % 3) * 30.f - 30.f, oy = float(i / 3) * 30.f - 30.f;
        for (auto [side, z] : {std::pair{-1.f, 0.f}, {1.f, 0.f}, {1.f, 50.f}, {-1.f, 50.f}})
            v.push_back({{ox + side * c, oy + side * s, z}});
        for (auto k : {0u, 1u, 2u, 2u, 3u, 0u}) x.push_back(i * 4 + k);
    }
    const auto t = snan::viewer::MakeThinGrass(v, x);
    REQUIRE(t);
    CHECK(t->vertices.size() == v.size());
    CHECK(t->indices.size() == x.size() / 3);
    const auto area = [](const auto& p, const auto& idx) {
        float sum = 0;
        for (std::size_t i = 0; i < idx.size(); i += 6)
            sum += std::hypot(p[idx[i + 1]].pos[0] - p[idx[i]].pos[0], p[idx[i + 1]].pos[1] - p[idx[i]].pos[1]) * 50.f;
        return sum;
    };
    CHECK(area(t->vertices, t->indices) > .5f * area(v, x));
    float radius = 0;
    for (auto& p : v) radius = std::max(radius, std::hypot(p.pos[0], p.pos[1]));
    for (auto& p : t->vertices) CHECK(std::hypot(p.pos[0], p.pos[1]) <= radius * snan::viewer::kThinGrassSpread * 1.0001f);
    // Two cards leave nothing to thin, and a bad index is refused.
    CHECK_FALSE(snan::viewer::MakeThinGrass(std::span(v).first(8), std::span(x).first(12)));
    x[0] = 99;
    CHECK_FALSE(snan::viewer::MakeThinGrass(v, x));
}
TEST_CASE("ENB ambient follows AmbientLightingIntensity at every hour, whatever the image-based lighting settings", "[ambient]") {
    auto path = std::filesystem::current_path() / ("ibl-ambient-" + std::to_string(GetCurrentProcessId()) + ".ini");
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() { std::error_code ec; std::filesystem::remove(path, ec); }
    } cleanup{path};
    {
        std::ofstream out(path);
        out << "[GLOBAL]\nUseEffect=true\n"
            << "[EFFECT]\nEnableImageBasedLighting=true\nEnableSkylighting=true\n"
            << "[ENVIRONMENT]\nIgnoreWeatherSystem=true\n";
        for (auto time : {"Dawn", "Sunrise", "Day", "Sunset", "Dusk", "Night"}) {
            out << "AmbientLightingIntensity" << time << "=1.0\n"
                << "DirectLightingIntensity" << time << "=0.8\n"
                << "FogColorMultiplier" << time << "=1.0\n"
                << "FogCurveMultiplier" << time << "=1.0\n";
        }
        out << "[SKY]\n"
            << "GradientIntensityDawn=0.25\nGradientIntensitySunrise=0.8\nGradientIntensityDay=1.5\n"
            << "GradientIntensitySunset=0.8\nGradientIntensityDusk=0.2\nGradientIntensityNight=0.12\n"
            << "[IMAGEBASEDLIGHTING]\n"
            << "MultiplicativeAmountDawn=0.6\nMultiplicativeAmountSunrise=0.6\nMultiplicativeAmountDay=0.45\n"
            << "MultiplicativeAmountSunset=0.6\nMultiplicativeAmountDusk=0.6\nMultiplicativeAmountNight=1.0\n"
            << "[WINDOWLIGHT]\nIgnoreWeatherSystem=true\n"
            << "IntensityDawn=0.1\nIntensitySunrise=0.35\nIntensityDay=1.1\n"
            << "IntensitySunset=1.2\nIntensityDusk=1.7\nIntensityNight=1.7\n";
    }
    const auto preset = ExteriorPreset::Load(path);
    REQUIRE(preset);
    const auto sunrise = preset->Sample({0, 1, 0, 0, 0, 0});
    const auto day = preset->Sample({0, 0, 1, 0, 0, 0});
    const auto sunset = preset->Sample({0, 0, 0, 1, 0, 0});
    const auto dusk = preset->Sample({0, 0, 0, 0, 1, 0});
    const auto night = preset->Sample({0, 0, 0, 0, 0, 1});
    REQUIRE((sunrise && day && sunset && dusk && night));
    for (const auto& light : {sunrise, day, sunset, dusk, night})
        CHECK(light->ambient == 1.0f);
    CHECK(day->HasWindowLight());
    CHECK(night->windowLightIntensity == 1.7f);

    SkyrimFrameSnapshot nightFrame{};
    nightFrame.sunColor = {1.f, 1.f, 1.f};
    nightFrame.sunAmbient = {1.f, 1.f, 1.f};
    nightFrame.directionalAmbient[2][0] = {1.f, 1.f, 1.f};
    nightFrame.directionalAmbientTransform[0] = {0.f, 0.f, 0.f, 1.f};
    night->Apply(nightFrame);
    CHECK(nightFrame.sunColor.x == 0.8f);
    CHECK(nightFrame.sunAmbient.x == 1.f);
    CHECK(nightFrame.directionalAmbient[2][0].x == 1.f);
    CHECK(nightFrame.directionalAmbientTransform[0].w == 1.f);
}

TEST_CASE("Exterior panes keep the same depth handoff at night and during the day", "[ambient][fx]") {
    SkyrimFrameSnapshot frame{};
    frame.settings.groundShadows = frame.settings.objectHandoff = frame.settings.enableDistantFx = true;
    frame.nativeShadowRange = 8145.f;
    DirectX::XMStoreFloat4x4(&frame.projMat, DirectX::XMMatrixPerspectiveFovLH(1.f, 1.f, 15.f, 353840.f));
    frame.viewProjMat = frame.projMat;
    for (const auto eye : {DirectX::XMFLOAT3{2500, -24000, 1500}, DirectX::XMFLOAT3{15250, -11000, -1100}}) {
        frame.posAdjust = eye;
        for (const float hour : {14.1f, 23.f}) {
            frame.gameHour = hour;
            const auto p = NaniteRuntimeBackend::MakeRenderParams(frame, false);
            CHECK(p.enableDistantFx);
            CHECK(p.nativeShadowRange == frame.nativeShadowRange);
            CHECK(p.windowGlowColor.x == (hour == 23.f ? 1.9f : 0.f));
        }
    }
    CHECK(NaniteRuntimeBackend::MakeRenderParams(frame, true).nativeShadowRange == 0.f);
    frame.parentLod = true;
    CHECK(NaniteRuntimeBackend::MakeRenderParams(frame, false).nativeShadowRange == 0.f);
}

TEST_CASE("Exterior window glow schedule is off during midday and ramps across dusk and dawn", "[ambient]") {
    CHECK(SkyrimFrameSnapshot::ComputeWindowGlowFactor(-1.f) == 0.f);
    CHECK(SkyrimFrameSnapshot::ComputeWindowGlowFactor(25.f) == 0.f);
    CHECK(SkyrimFrameSnapshot::ComputeWindowGlowFactor(std::numeric_limits<float>::quiet_NaN()) == 0.f);
    CHECK(SkyrimFrameSnapshot::ComputeWindowGlowFactor(7.5f) == 0.f);
    CHECK(SkyrimFrameSnapshot::ComputeWindowGlowFactor(11.0f) == 0.f);
    CHECK(SkyrimFrameSnapshot::ComputeWindowGlowFactor(18.0f) == 0.f);
    CHECK(SkyrimFrameSnapshot::ComputeWindowGlowFactor(19.0f) == 0.5f);
    CHECK(SkyrimFrameSnapshot::ComputeWindowGlowFactor(20.0f) == 1.f);
    CHECK(SkyrimFrameSnapshot::ComputeWindowGlowFactor(23.0f) == 1.f);
    CHECK(SkyrimFrameSnapshot::ComputeWindowGlowFactor(0.0f) == 1.f);
    CHECK(SkyrimFrameSnapshot::ComputeWindowGlowFactor(5.0f) == 1.f);
    CHECK(SkyrimFrameSnapshot::ComputeWindowGlowFactor(6.25f) == 0.5f);
}

TEST_CASE("Per-weather ENB presets load _weatherlist.ini, match 24-bit form IDs, inherit global flags, and blend transitions", "[ambient]") {
    const auto dir = std::filesystem::current_path() / ("enb-weather-" + std::to_string(GetCurrentProcessId()));
    struct Cleanup {
        std::filesystem::path dir;
        ~Cleanup() { std::error_code ec; std::filesystem::remove_all(dir, ec); }
    } cleanup{dir};
    std::error_code ec;
    std::filesystem::create_directories(dir / "enbseries" / "Weather", ec);

    const auto mainIni = dir / "enbseries.ini";
    {
        std::ofstream out(mainIni);
        out << "[GLOBAL]\nUseEffect=true\n"
            << "[WEATHER]\nEnableMultipleWeathers=true\n"
            << "[EFFECT]\nEnableImageBasedLighting=true\nEnableSkylighting=true\n"
            << "[ENVIRONMENT]\nIgnoreWeatherSystem=false\n"
            << "DirectLightingColorFilterHDRWeighting=false\n"
            << "FogColorFilterHDRWeighting=false\n";
        for (auto time : {"Dawn", "Sunrise", "Day", "Sunset", "Dusk", "Night"}) {
            out << "AmbientLightingIntensity" << time << "=0.9\n"
                << "DirectLightingIntensity" << time << "=1.0\n"
                << "FogColorMultiplier" << time << "=1.0\n"
                << "FogCurveMultiplier" << time << "=1.0\n"
                << "FogAmountMultiplier" << time << "=1.0\n"
                << "FogColorCurve" << time << "=1.0\n"
                << "FogColorFilterAmount" << time << "=0.0\n"
                << "FogColorFilter" << time << "=1, 1, 1\n";
        }
        out << "[SKY]\nIgnoreWeatherSystem=false\n"
            << "GradientIntensityDawn=0.25\nGradientIntensitySunrise=0.8\nGradientIntensityDay=1.5\n"
            << "GradientIntensitySunset=0.8\nGradientIntensityDusk=0.2\nGradientIntensityNight=0.12\n"
            << "[IMAGEBASEDLIGHTING]\nIgnoreWeatherSystem=false\n"
            << "MultiplicativeAmountDawn=0.6\nMultiplicativeAmountSunrise=0.6\nMultiplicativeAmountDay=0.35\n"
            << "MultiplicativeAmountSunset=0.6\nMultiplicativeAmountDusk=0.6\nMultiplicativeAmountNight=1.0\n"
            << "[WINDOWLIGHT]\nIgnoreWeatherSystem=true\n"
            << "IntensityDawn=0.1\nIntensitySunrise=0.35\nIntensityDay=1.1\n"
            << "IntensitySunset=1.2\nIntensityDusk=1.7\nIntensityNight=0.45\n";
    }
    // Missing _weatherlist.ini must fail cleanly.
    CHECK_FALSE(ExteriorPreset::Load(mainIni));

    {
        std::ofstream out(dir / "enbseries" / "_weatherlist.ini");
        out << "[WEATHER001]\nFileName=Weather/Clear_PF.ini\nWeatherIDs=81a, 10a234,\n"
            << "[WEATHER002]\nFileName=Weather/Storm.ini\nWeatherIDs=0x10a242\n"
            << "[WEATHER003]\nFileName=\nWeatherIDs=12345\n"
            << "[WEATHER004]\nFileName=Weather/Missing.ini\nWeatherIDs=99999\n";
    }
    {
        std::ofstream out(dir / "enbseries" / "Weather" / "Clear_PF.ini");
        out << "[ENVIRONMENT]\n";
        for (auto time : {"Dawn", "Sunrise", "Day", "Sunset", "Dusk", "Night"}) {
            const bool night = std::string_view(time) == "Night";
            out << "AmbientLightingIntensity" << time << "=" << (night ? "0.24" : "1.05") << '\n'
                << "DirectLightingIntensity" << time << "=" << (night ? "0.5" : "1.0") << '\n'
                << "FogColorMultiplier" << time << "=" << (night ? "0.2" : "1.85") << '\n'
                << "FogCurveMultiplier" << time << "=" << (night ? "0.7" : "0.9") << '\n'
                << "FogAmountMultiplier" << time << "=" << (night ? "2.0" : "1.25") << '\n'
                << "FogColorCurve" << time << "=" << (night ? "1.0" : "1.4") << '\n'
                << "FogColorFilterAmount" << time << "=" << (night ? "0.02" : "0.0") << '\n'
                << "FogColorFilter" << time << "=" << (night ? "0.275, 0.275, 0.275" : "0.294, 0.412, 0.765") << '\n';
        }
        out << "[SKY]\n"
            << "GradientIntensityDawn=1.15\nGradientIntensitySunrise=1.2\nGradientIntensityDay=1.65\n"
            << "GradientIntensitySunset=1.2\nGradientIntensityDusk=1.0\nGradientIntensityNight=0.400001\n"
            << "[IMAGEBASEDLIGHTING]\n"
            << "MultiplicativeAmountDawn=0.5\nMultiplicativeAmountSunrise=0.5\nMultiplicativeAmountDay=0.15\n"
            << "MultiplicativeAmountSunset=0.55\nMultiplicativeAmountDusk=1.0\nMultiplicativeAmountNight=1.0\n"
            << "[WINDOWLIGHT]\n"
            << "IntensityDawn=0.85\nIntensitySunrise=0.85\nIntensityDay=0.7\n"
            << "IntensitySunset=0.85\nIntensityDusk=0.85\nIntensityNight=0.9\n";
    }
    {
        std::ofstream out(dir / "enbseries" / "Weather" / "Storm.ini");
        out << "[ENVIRONMENT]\n";
        for (auto time : {"Dawn", "Sunrise", "Day", "Sunset", "Dusk", "Night"}) {
            out << "AmbientLightingIntensity" << time << "=0.44\n"
                << "DirectLightingIntensity" << time << "=0.30\n"
                << "FogColorMultiplier" << time << "=0.60\n"
                << "FogCurveMultiplier" << time << "=1.10\n"
                << "FogAmountMultiplier" << time << "=1.0\n"
                << "FogColorCurve" << time << "=1.0\n"
                << "FogColorFilterAmount" << time << "=0.0\n"
                << "FogColorFilter" << time << "=1, 1, 1\n";
        }
    }

    const auto preset = ExteriorPreset::Load(mainIni);
    REQUIRE(preset);
    CHECK(preset->HasWeatherPresets());
    CHECK(preset->WeatherPresetCount() == 2);
    CHECK(preset->WeatherIdCount() == 3);
    CHECK(preset->MatchesWeather(0x0000081Au));
    CHECK(preset->MatchesWeather(0x0510A234u)); // Matches lower 24-bit form ID across load-order prefix.
    CHECK(preset->MatchesWeather(0x0010A242u));
    CHECK_FALSE(preset->MatchesWeather(0x00099999u));

    const auto clearNight = preset->SampleWeather({0, 0, 0, 0, 0, 1}, 0x0000081Au);
    REQUIRE(clearNight);
    CHECK(std::abs(clearNight->ambient - 0.24f) < 1e-5f);
    CHECK(std::abs(clearNight->direct - 0.50f) < 1e-5f);
    CHECK(std::abs(clearNight->fogColor - 0.20f) < 1e-5f);
    CHECK(clearNight->HasImageFog());
    // Global [WINDOWLIGHT] IgnoreWeatherSystem=true must win over Clear_PF.ini's 0.9.
    CHECK(clearNight->HasWindowLight());
    CHECK(std::abs(clearNight->windowLightIntensity - 0.45f) < 1e-5f);

    const auto clearDay = preset->SampleWeather({0, 0, 1, 0, 0, 0}, 0x0510A234u);
    REQUIRE(clearDay);
    CHECK(std::abs(clearDay->ambient - 1.05f) < 1e-5f);

    // Unmapped weather falls back cleanly to global enbseries.ini slots.
    const auto fallbackNight = preset->SampleWeather({0, 0, 0, 0, 0, 1}, 0x00099999u);
    REQUIRE(fallbackNight);
    CHECK(std::abs(fallbackNight->ambient - 0.90f) < 1e-5f);
    CHECK(std::abs(fallbackNight->direct - 1.00f) < 1e-5f);

    // 50% transition from Storm (0x10a242) to Clear_PF (0x81a) blends smoothly.
    const auto blended = preset->SampleWeather({0, 0, 0, 0, 0, 1}, 0x0000081Au, 0x0010A242u, 0.5f);
    REQUIRE(blended);
    CHECK(std::abs(blended->ambient - 0.34f) < 1e-5f);
    CHECK(std::abs(blended->direct - 0.40f) < 1e-5f);
    CHECK(std::abs(blended->fogColor - 0.40f) < 1e-5f);
}

TEST_CASE("Runtime support allowlist and AE 1.7.99+ subsegment guard selection", "[guards][se-parity]") {
    using namespace snan::skse::guards;
    CHECK(IsSupportedRuntimeVersion(1, 5, 97));
    CHECK(IsSupportedRuntimeVersion(1, 6, 1170));
    CHECK(IsSupportedRuntimeVersion(1, 6, 1179));
    CHECK(IsSupportedRuntimeVersion(1, 7, 104));
    CHECK_FALSE(IsSupportedRuntimeVersion(1, 5, 80));
    CHECK_FALSE(IsSupportedRuntimeVersion(1, 6, 640));
    CHECK_FALSE(IsSupportedRuntimeVersion(1, 6, 659));
    CHECK_FALSE(IsSupportedRuntimeVersion(1, 6, 1130));
    CHECK_FALSE(IsSupportedRuntimeVersion(1, 7, 99));
    CHECK_FALSE(IsSupportedRuntimeVersion(2, 0, 0));

    const auto ae1170 = SelectAeSubsegmentsGuard(1, 6, 1170);
    CHECK(ae1170.addressLibId == kAeUpdateSubsegIdPre1799);
    CHECK(ae1170.prologue.size() == kAeSubsegProloguePre1799.size());

    const auto gog1179 = SelectAeSubsegmentsGuard(1, 6, 1179);
    CHECK(gog1179.addressLibId == kAeUpdateSubsegIdPre1799);
    CHECK(gog1179.prologue.size() == kAeSubsegProloguePre1799.size());

    const auto ae17104 = SelectAeSubsegmentsGuard(1, 7, 104);
    CHECK(ae17104.addressLibId == kAeUpdateSubsegId1799Plus);
    CHECK(ae17104.prologue.size() == kAeSubsegPrologue1799Plus.size());

    // Every SE 1.5.97 and AE 1.6.1170/1.7.104 guarded prologue must satisfy SafePrologueLength >= 5.
    CHECK(SafePrologueLength(kSeFinishPrologue.data(), kSeFinishPrologue.size()) >= 5u);
    CHECK(SafePrologueLength(kSeSubsegPrologue.data(), kSeSubsegPrologue.size()) >= 5u);
    CHECK(SafePrologueLength(kAeFinishPrologue.data(), kAeFinishPrologue.size()) >= 5u);
    CHECK(SafePrologueLength(kAeSubsegProloguePre1799.data(), kAeSubsegProloguePre1799.size()) >= 5u);
    CHECK(SafePrologueLength(kAeSubsegPrologue1799Plus.data(), kAeSubsegPrologue1799Plus.size()) >= 5u);
    CHECK(SafePrologueLength(kAeDetachAllPrologue.data(), kAeDetachAllPrologue.size()) >= 5u);
    CHECK(SafePrologueLength(kAeEnterMapPrologue.data(), kAeEnterMapPrologue.size()) >= 5u);
    CHECK(SafePrologueLength(kAeExitMapPrologue.data(), kAeExitMapPrologue.size()) >= 5u);
    CHECK(SafePrologueLength(kAeSetVisiblePrologue.data(), kAeSetVisiblePrologue.size()) >= 5u);
}

TEST_CASE("Terrain-node byte scanners require unique matches and decode SE/AE release sites fail-closed",
          "[guards][se-parity]") {
    using namespace snan::skse::guards;
    // UpdateObjects null-branch patch planner (same 38-byte bug at SE +0x1D8 and AE +0x2A5).
    std::vector<std::uint8_t> buf(0x300, 0x90u);
    CHECK_FALSE(PlanUniqueBytePatch(buf, kAeUpdateObjectsNullBranch, kAeUpdateObjectsPatchOffset,
                                    kAeUpdateObjectsPatchedDisp).has_value());
    std::copy(kAeUpdateObjectsNullBranch.begin(), kAeUpdateObjectsNullBranch.end(), buf.begin() + 0x1D8);
    const auto plan = PlanUniqueBytePatch(buf, kAeUpdateObjectsNullBranch, kAeUpdateObjectsPatchOffset,
                                          kAeUpdateObjectsPatchedDisp);
    REQUIRE(plan.has_value());
    CHECK(plan->offset == 0x1D8u + 8u);
    CHECK(plan->expectedByte == 0x12u);
    CHECK(plan->replacementByte == 0x1Du);

    // Ambiguous duplicate match must fail closed.
    std::copy(kAeUpdateObjectsNullBranch.begin(), kAeUpdateObjectsNullBranch.end(), buf.begin() + 0x240);
    CHECK_FALSE(PlanUniqueBytePatch(buf, kAeUpdateObjectsNullBranch, kAeUpdateObjectsPatchOffset,
                                    kAeUpdateObjectsPatchedDisp).has_value());

    // AE DetachAll direct call resolution (+0x17D prefix -> +0x18A E8 rel32).
    std::vector<std::uint8_t> aeDetach(0x1FB, 0x90u);
    std::copy(kAeDetachAllReleaseSite.begin(), kAeDetachAllReleaseSite.end(), aeDetach.begin() + 0x17D);
    CHECK_FALSE(FindUniqueDirectCallAfterPattern(aeDetach, kAeDetachAllReleaseSite, kAeDetachAllReleaseSite.size())
                    .has_value());
    aeDetach[0x18A] = 0xE8u;
    const auto aeCall = FindUniqueDirectCallAfterPattern(aeDetach, kAeDetachAllReleaseSite,
                                                         kAeDetachAllReleaseSite.size());
    REQUIRE(aeCall.has_value());
    CHECK(*aeCall == 0x18Au);

    // SE 1.5.97 DetachAll inlined release sequence (+0x1C5..+0x1E4).
    static constexpr std::array<std::uint8_t, 32> kSeDetachSite{
        0x48, 0x8B, 0x53, 0x28, 0x48, 0x85, 0xD2, 0x74, 0x17, 0x48, 0x89, 0x6B, 0x28,
        0x48, 0x8B, 0x0D, 0x7F, 0xA9, 0xA5, 0x02,
        0x48, 0x81, 0xC1, 0xD0, 0x00, 0x00, 0x00,
        0xE8, 0x7B, 0x13, 0xFF, 0xFF,
    };
    std::vector<std::uint8_t> seDetach(0x265, 0x90u);
    std::copy(kSeDetachSite.begin(), kSeDetachSite.end(), seDetach.begin() + 0x1C5);
    const auto seSite = FindSeDetachAllReleaseSite(seDetach);
    REQUIRE(seSite.has_value());
    CHECK(seSite->ripLoadOffset == 0x1D2u);
    CHECK(seSite->callOffset == 0x1E0u);

    // Mutating pool offset or call opcode must reject cleanly.
    auto badPool = seDetach;
    badPool[0x1DC] = 0xC0u;
    CHECK_FALSE(FindSeDetachAllReleaseSite(badPool).has_value());
    auto badCall = seDetach;
    badCall[0x1E0] = 0xE9u;
    CHECK_FALSE(FindSeDetachAllReleaseSite(badCall).has_value());
}

TEST_CASE("Water reflection classification distinguishes planar, cubemap, interior and invalid planes",
          "[water-reflection]") {
    using namespace snan::skse::water;
    const auto planar = ClassifyReflection(0u, {0.f, 0.f, 2.f}, 200.f, false);
    CHECK(planar.kind == ReflectionKind::Planar);
    CHECK(planar.hasClipPlane);
    CHECK_FALSE(planar.invalidPlane);
    CHECK(std::abs(planar.clipPlane.z - 1.f) < 1e-6f);
    CHECK(std::abs(planar.clipPlane.w + 100.f) < 1e-5f);

    const auto worldOrigin = ClassifyReflection(kFlagWorldOrigin, {0.f, 0.f, -1.f}, -50.f, false);
    CHECK(worldOrigin.kind == ReflectionKind::Planar);
    CHECK(worldOrigin.hasClipPlane);
    CHECK(std::abs(worldOrigin.clipPlane.z + 1.f) < 1e-6f);
    CHECK(std::abs(worldOrigin.clipPlane.w - 50.f) < 1e-5f);

    const auto staticCube = ClassifyReflection(kFlagStaticCubemap, {0.f, 0.f, 1.f}, 100.f, false);
    CHECK(staticCube.kind == ReflectionKind::Cubemap);
    CHECK_FALSE(staticCube.hasClipPlane);

    const auto dynCube = ClassifyReflection(kFlagDynamicCubemap, {0.f, 0.f, 1.f}, 100.f, false);
    CHECK(dynCube.kind == ReflectionKind::Cubemap);
    CHECK_FALSE(dynCube.hasClipPlane);

    const auto boundCube = ClassifyReflection(0u, {0.f, 0.f, 1.f}, 100.f, true);
    CHECK(boundCube.kind == ReflectionKind::Cubemap);
    CHECK_FALSE(boundCube.hasClipPlane);

    CHECK(ClassifyReflection(kFlagInterior, {0.f, 0.f, 1.f}, 0.f, false).kind == ReflectionKind::Skip);
    CHECK(ClassifyReflection(kFlagDontUpdate, {0.f, 0.f, 1.f}, 0.f, false).kind == ReflectionKind::Skip);

    const auto zeroNorm = ClassifyReflection(0u, {0.f, 0.f, 0.f}, 100.f, false);
    CHECK(zeroNorm.kind == ReflectionKind::Planar);
    CHECK_FALSE(zeroNorm.hasClipPlane);
    CHECK(zeroNorm.invalidPlane);

    const auto nanPlane = ClassifyReflection(0u, {0.f, 0.f, 1.f}, std::numeric_limits<float>::quiet_NaN(), false);
    CHECK(nanPlane.invalidPlane);
    CHECK_FALSE(nanPlane.hasClipPlane);
}

TEST_CASE("Water reflection camera, viewport, targets, suppression gate, and parent water world",
          "[water-reflection]") {
    using namespace snan::skse::water;
    DirectX::XMFLOAT4X4 validMat{};
    DirectX::XMStoreFloat4x4(&validMat, DirectX::XMMatrixPerspectiveFovLH(1.2f, 16.f / 9.f, 15.f, 100000.f));
    CHECK(ValidateReflectionCamera(validMat, {1.f, 2.f, 3.f}, {1.f, 2.f, 3.f}));
    DirectX::XMFLOAT4X4 zeroMat{};
    CHECK_FALSE(ValidateReflectionCamera(zeroMat, {1.f, 2.f, 3.f}, {1.f, 2.f, 3.f}));
    auto nanMat = validMat;
    nanMat._43 = std::numeric_limits<float>::quiet_NaN();
    CHECK_FALSE(ValidateReflectionCamera(nanMat, {1.f, 2.f, 3.f}, {1.f, 2.f, 3.f}));
    CHECK_FALSE(ValidateReflectionCamera(validMat, {std::numeric_limits<float>::infinity(), 0.f, 0.f}, {0.f, 0.f, 0.f}));

    // Viewport fallback chain: bound -> shadow -> RT dims -> reject.
    const D3D11_VIEWPORT goodBound{0.f, 0.f, 512.f, 512.f, 0.f, 1.f};
    auto vp = ResolveReflectionViewport(1u, goodBound, 256.f, 256.f, 512u, 512u);
    CHECK(vp.valid);
    CHECK_FALSE(vp.synthesized);
    CHECK(vp.viewport.Width == 512.f);

    const D3D11_VIEWPORT emptyBound{};
    vp = ResolveReflectionViewport(0u, emptyBound, 256.f, 256.f, 512u, 512u);
    CHECK(vp.valid);
    CHECK(vp.synthesized);
    CHECK(vp.viewport.Width == 256.f);

    vp = ResolveReflectionViewport(0u, emptyBound, 0.f, 0.f, 512u, 512u);
    CHECK(vp.valid);
    CHECK(vp.synthesized);
    CHECK(vp.viewport.Width == 512.f);

    const D3D11_VIEWPORT oversized{0.f, 0.f, 1024.f, 1024.f, 0.f, 1.f};
    vp = ResolveReflectionViewport(1u, oversized, 0.f, 0.f, 512u, 512u);
    CHECK(vp.valid);
    CHECK(vp.synthesized);
    CHECK(vp.viewport.Width == 512.f);
    CHECK_FALSE(ResolveReflectionViewport(0u, emptyBound, 0.f, 0.f, 0u, 0u).valid);

    // Target compatibility checks.
    const ReflectionTargetDesc rt512{512u, 512u, 1u, false};
    CHECK(AreReflectionTargetsCompatible(true, false, rt512, true, rt512));
    CHECK(AreReflectionTargetsCompatible(true, false, rt512, false, {}));
    CHECK_FALSE(AreReflectionTargetsCompatible(false, false, rt512, false, {}));
    CHECK_FALSE(AreReflectionTargetsCompatible(true, true, rt512, true, rt512));
    CHECK_FALSE(AreReflectionTargetsCompatible(true, false, rt512, true, {512u, 512u, 1u, true}));
    CHECK_FALSE(AreReflectionTargetsCompatible(true, false, rt512, true, {256u, 256u, 1u, false}));
    CHECK_FALSE(AreReflectionTargetsCompatible(true, false, rt512, true, {512u, 512u, 4u, false}));

    // Reflection suppression hysteresis gate.
    ReflectionSuppressionGate gate;
    CHECK(gate.ShouldSuppress(true, true, true, false, false, false));
    CHECK_FALSE(gate.ShouldSuppress(true, false, true, false, false, false));
    CHECK_FALSE(gate.ShouldSuppress(true, true, true, true, false, false));
    CHECK_FALSE(gate.ShouldSuppress(true, true, true, false, true, false));
    CHECK_FALSE(gate.ShouldSuppress(true, true, true, false, false, true));
    gate.OnReflectionResult(false);
    gate.OnReflectionResult(false);
    CHECK(gate.ShouldSuppress(true, true, true, false, false, false));
    gate.OnReflectionResult(false);
    CHECK_FALSE(gate.ShouldSuppress(true, true, true, false, false, false));
    gate.OnReflectionResult(true);
    CHECK(gate.ShouldSuppress(true, true, true, false, false, false));

    // Parent worldspace kUseWaterData walk with cycle guard.
    struct FakeWorld {
        const FakeWorld* parent{};
        bool useWater{};
        float waterHeight{};
    };
    FakeWorld root{nullptr, false, -14000.f};
    FakeWorld mid{&root, true, 0.f};
    FakeWorld leaf{&mid, true, 0.f};
    FakeWorld overrideLeaf{&mid, false, -500.f};
    auto resolve = [](const FakeWorld* w) {
        return ResolveWaterOwnerWorld(w, [](const FakeWorld& x) { return x.parent; },
                                      [](const FakeWorld& x) { return x.useWater; });
    };
    CHECK(resolve(nullptr) == nullptr);
    CHECK(resolve(&leaf) == &root);
    CHECK(resolve(&overrideLeaf) == &overrideLeaf);
    FakeWorld cycA{nullptr, true, 1.f}, cycB{&cycA, true, 2.f};
    cycA.parent = &cycB;
    CHECK(resolve(&cycA) == &cycB);
}

TEST_CASE("ground blend moves between cells in real time") {
    GroundFade fade;
    CHECK(fade.Update(2048, 2048, 10, 4).x == 2048.f); // nothing to fade from yet
    CHECK(fade.Update(6144, 2048, 20, 4).x == 2048.f);
    CHECK(fade.Update(6144, 2048, 22, 4).x == 4096.f);
    // A second border during the fade goes on from where the first one had got to.
    auto b = fade.Update(6144, 6144, 22, 4);
    CHECK(b.x == 4096.f);
    CHECK(b.y == 2048.f);
    b = fade.Update(6144, 6144, 27, 4);
    CHECK(b.x == 6144.f);
    CHECK(b.y == 6144.f);
    CHECK(fade.Update(90112, 6144, 30, 4).x == 90112.f); // a teleport
}

TEST_CASE("Hitch timing partitions BeginHook, ReflectionFinish, OtherFinish, and Between intervals cleanly",
          "[hitch][benchmark]") {
    using Part = FrameHitch::Part;
    const auto at = [](int ms) { return FrameHitch::Time{} + std::chrono::milliseconds(ms); };
    FrameHitch trace;
    CHECK_FALSE(trace.Boundary(10, true, at(0)));
    auto prev = trace.Enter(Part::Prepare, at(2));
    trace.Enter(prev, at(5));
    prev = trace.Enter(Part::ReflectionFinish, at(10));
    trace.Enter(prev, at(45)); // 35 ms water reflection finish
    prev = trace.Enter(Part::OtherFinish, at(50));
    trace.Enter(prev, at(62)); // 12 ms other finish
    prev = trace.Enter(Part::End, at(65));
    trace.Enter(prev, at(75)); // 10 ms End
    trace.MarkBetween(at(75));
    prev = trace.Enter(Part::BeginHook, at(115)); // 40 ms Between
    trace.Enter(prev, at(123));                   // 8 ms BeginHook -> returns to Between
    const auto hit = trace.Boundary(11, true, at(125)); // +2 ms Between
    REQUIRE(hit.has_value());
    CHECK(hit->frame == 10);
    CHECK(hit->totalMs == 125.0);
    CHECK((*hit)[Part::Prepare] == 3.0);
    CHECK((*hit)[Part::ReflectionFinish] == 35.0);
    CHECK((*hit)[Part::OtherFinish] == 12.0);
    CHECK((*hit)[Part::End] == 10.0);
    CHECK((*hit)[Part::Between] == 42.0);
    CHECK((*hit)[Part::BeginHook] == 8.0);
    CHECK((*hit)[Part::Other] == 15.0);
    double sum = 0.0;
    for (std::size_t i = 0; i < static_cast<std::size_t>(Part::Count); ++i)
        sum += hit->time[i];
    CHECK(sum == hit->totalMs);
}
