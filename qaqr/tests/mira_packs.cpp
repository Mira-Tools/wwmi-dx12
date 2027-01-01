// A Mod folder switched off and another one on while no script is loaded again, as far as the add-on has a part in it:
// the textures in the game's table and in memory, the sections it runs by itself, and what a rehearsal leaves behind.
#include "mira_table.h"
#include "../../reshade_addon/addon/settings.h"
#include "../../reshade_addon/mira/engine/pack_port.h"
#include "../../reshade_addon/mods/mod_registry.h"
#include "../../reshade_addon/textures/tex_defer.h"
#include "../../reshade_addon/textures/tex_gc.h"
#include "../../reshade_addon/textures/tex_replace.h"
#include "Mira/Perf.h"
#include <atomic>
#include <map>
#include <thread>

namespace MigotoPort {
void FlushPendingUploads(ID3D12GraphicsCommandList* cl);
}

namespace {
std::string Dds(char color)
{
    uint32_t h[32] = { 0x20534444, 124, 0x0000100F, 16, 16, 64 };
    h[19] = 32;
    h[20] = 0x41; // RGB with alpha
    h[22] = 32;
    h[23] = 0xFF;
    h[24] = 0xFF00;
    h[25] = 0xFF0000;
    h[26] = 0xFF000000;
    h[27] = 0x1000;
    return std::string(reinterpret_cast<const char*>(h), sizeof h) + std::string(16 * 16 * 4, color);
}

// One of the two outfits for the same character.
std::string Outfit(const char* name, int indices)
{
    std::string text = "namespace = " + std::string(name) + R"(
[Constants]
global $frames = 0
global $drawn = 0
[Present]
$frames = $frames + 1
[KeyCoat]
key = F8
$frames = 0
[TextureOverrideBody]
hash = 11112222
match_first_index = 0
match_index_count = 300
handling = skip
vb0 = ResourceVertices
ib = ResourceIndices
ps-t3 = ResourceSkin
$drawn = $drawn + 1
drawindexed = COUNT, 0, 0
[TextureOverrideSkin]
hash = 55556666
this = ResourceSkin
[ResourceVertices]
type = Buffer
format = R32_FLOAT
data = 1 2 3 4
[ResourceIndices]
type = Buffer
format = R32_UINT
data = 0 1 2 0 1 2
[ResourceSkin]
filename = skin.dds
)";
    text.replace(text.find("COUNT"), 5, std::to_string(indices));
    return text;
}

std::vector<int> g_drawn;

float Var(const wchar_t* ns, const wchar_t* name)
{
    return PortApi::GetVarNs(ns, name, -1.f);
}

ID3D12Resource* Skin(const wchar_t* ns)
{
    std::pair<std::wstring, ID3D12Resource*> wanted{ std::wstring(L"resource\\") + ns + L"\\skin", nullptr };
    PortApi::ForEachCustomResource(
        [](const wchar_t* name, const wchar_t*, int, bool, ID3D12Resource* res, void* user) {
            auto& w = *static_cast<std::pair<std::wstring, ID3D12Resource*>*>(user);
            if (w.first == name) w.second = res;
        },
        &wanted);
    return wanted.second;
}

// `"index":N` of each folder of a `pack` reply by its path, as the reply writes it.
struct Packs {
    std::string generation;
    std::map<std::string, std::string> index;
    std::string reply;
    std::string Row(const std::string& path) const
    {
        const size_t at = reply.find("\"path\":\"" + path + "\"");
        return at == reply.npos ? "" : reply.substr(at, reply.find('}', at) - at);
    }
};
} // namespace

void TestPacks()
{
    Gpu gpu;
    const auto root = Scripts(gpu, "packs",
        { { "d3dx.ini", "[System]\ncheck_foreground_window = 0\nconfig_initialization_delay = 0\n"
                        "[Include]\ninclude_recursive = Mods\n" },
            { "Mods/Role/A/mod.ini", Outfit("a", 30) }, { "Mods/Role/A/skin.dds", Dds(0x7f) },
            { "Mods/Role/A/More/part.ini", "[TextureOverrideMore]\nhash = 11113333\nhandling = skip\n" },
            { "Mods/Role/B/mod.ini", Outfit("b", 60) }, { "Mods/Role/B/skin.dds", Dds(0x3f) },
            { "Mods/Lib/lib.ini", "namespace = lib\n[CommandListCount]\n$count = $count + 1\n[Constants]\nglobal $count = 0\n" },
            { "Mods/User/user.ini", "namespace = user\n[TextureOverrideU]\nhash = 11114444\nrun = CommandList\\lib\\Count\n" },
            { "Mods/alone.ini", "[TextureOverrideAlone]\nhash = 11115555\nhandling = skip\n" },
            { "mira-packs.ini", "[packs]\noff = Mods\\Role\\B\n" } });
    FakeApi fake(gpu.device.Get());
    g_mod_textures.Init(fake.Device());
    g_mod_textures.LoadTextureOverrides();
    g_settings.background_loading = true;
    g_tex_defer.Start();
    PortApi::SetDrawCallback(
        [](const PortApi::ModDraw& draw, void*) { g_drawn.push_back((int)draw.count); }, nullptr);

    // The game draws the character, whose texture lies in two slots, in every frame.
    Table table(gpu);
    ID3D12Resource* skin = nullptr;
    ID3D12Resource* const game_vertices = table.Texture(0x12121212);
    const PortApi::ModDraw draw{ true, 300, 0, 0, 1, 0, true };
    std::vector<std::pair<int, ID3D12Resource*>> seen; // indices drawn and the texture in the table, by frame
    const auto body = [&] {
        g_drawn.clear();
        auto info = draw.Info();
        for (const wchar_t* const ns : { L"a", L"b" }) PortApi::RunSectionByName(Section(ns, L"body").c_str(), &info);
        PortApi::RunPendingPost();
        return info.skip;
    };
    const char* doing = "start";
    int uneven = 0;
    bool written = true; // the second slot, since the scripts were loaded: a load knows the last one of each texture
    const auto frame = [&] {
        gpu.Begin();
        MigotoPort::FlushPendingUploads(gpu.list.Get());
        gpu.Submit();
        Frame(gpu);
        {
            const ModSetStepScope set_scope;
            g_mod_textures.SubstantiateWclResources();
            g_tex_place.ApplyQueued();
        }
        g_tex_replace.Tick(gpu.queue.Get());
        const bool skipped = body();
        int drawn = 0;
        for (const int n : g_drawn) drawn += n;
        ID3D12Resource* in_table = nullptr;
        if (skin) {
            ResInfo now;
            REQUIRE(g_descriptors.Find({ reinterpret_cast<uint64_t>(table.table.Get()), 3 }, now));
            in_table = now.swapped;
            // What the shadow says and what lies in the heap, in both slots.
            if (!in_table != table.Game(3) || (written && !in_table != table.Game(9))) {
                if (!uneven++)
                    printf("  %s frame %zu: the slots of one texture have %s and %s\n", doing, seen.size(),
                        table.Game(3) ? "the game's" : "a mod's", table.Game(9) ? "the game's" : "a mod's");
            }
        }
        CHECK(skipped == (drawn != 0));
        seen.push_back({ drawn, in_table });
    };
    const auto until = [&](auto&& done, int frames = 2000) {
        for (int i = 0; i < frames && !done(); ++i) {
            frame();
            Sleep(1);
        }
        return done();
    };
    REQUIRE(until([] { return Skin(L"a") && !g_tex_defer.Loading(); }));
    for (int i = 0; i < 5; ++i) frame();
    skin = table.Texture(0x55556666);
    table.Write(3, skin);
    table.Write(9, skin);
    table.Write(4, game_vertices);

    Client client;
    REQUIRE(client.Open());
    const auto ask = [&](const std::string& words) {
        static std::string s_doing;
        doing = (s_doing = words).c_str();
        CHECK(!std::exchange(uneven, 0));
        std::string reply;
        std::atomic<bool> done{ false };
        std::thread asker([&] {
            reply = client.Ask(words);
            done = true;
        });
        while (!done) {
            frame();
            Sleep(1);
        }
        asker.join();
        return reply;
    };
    const auto list = [&] {
        Packs p;
        p.reply = ask("pack");
        for (size_t at = 0; (at = p.reply.find("\"index\":", at)) != p.reply.npos;) {
            const size_t path = p.reply.find("\"path\":\"", at) + 8;
            p.index[p.reply.substr(path, p.reply.find('"', path) - path)] =
                p.reply.substr(at + 8, p.reply.find(',', at) - at - 8);
            at = path;
        }
        const size_t at = p.reply.find("\"generation\":") + 13;
        p.generation = p.reply.substr(at, p.reply.find(',', at) - at);
        return p;
    };

    // Off from the start, by the file: nothing of B runs or shows, and its texture was not loaded.
    CHECK(until([&] { return !table.Game(3); }, 20));
    ID3D12Resource* const skin_a = Skin(L"a");
    Packs packs = list();
    CHECK(Has(packs.Row("Mods\\\\Role\\\\B"), "\"enabled\":false") && Has(packs.Row("Mods\\\\Role\\\\A"), "\"enabled\":true"));
    CHECK(Has(packs.Row("Mods\\\\Role\\\\A"), "\"scripts\":2"));
    CHECK(Var(L"b", L"frames") == 0.f && Var(L"b", L"drawn") == 0.f && !Skin(L"b") && Var(L"a", L"drawn") > 1.f);
    CHECK(seen.back() == std::pair(30, skin_a));
    // The add-on's own idea of what one Mod is has the same borders.
    {
        std::map<std::string, std::string> mine;
        const PortApi::EngineScope engine;
        for (const DiscoveredMod& mod : ModRegistry::Discover()) {
            std::string path = "Mods\\\\";
            for (const wchar_t c : mod.name) path += c == L'\\' ? "\\\\" : std::string(1, (char)c);
            for (const ModIni& ini : mod.inis) {
                const uint32_t pack = MiraPort::PackOfNamespace(ini.ns.c_str());
                if (pack == MiraPort::NoPack) continue; // a script of lists alone has no draws
                CHECK(packs.index[path] == std::to_string(pack));
                mine[path] = std::to_string(pack);
            }
        }
        CHECK(mine.size() == 4 && packs.index.size() == 5); // all but the library
    }

    // One for the other, in one request: until B is ready A stays, and no frame has both, neither or the game's.
    const auto change = [&](const char* on, const char* off) {
        seen.clear();
        const std::string reply = ask("pack enable " + packs.generation + " " + packs.index[on] + " disable " + packs.index[off]);
        CHECK(Has(reply, "\"ok\":true"));
        packs = list();
        return reply;
    };
    const unsigned load = PortApi::LoadGeneration();
    const float a_drawn = Var(L"a", L"drawn");
    change("Mods\\\\Role\\\\B", "Mods\\\\Role\\\\A");
    for (int i = 0; i < 5; ++i) frame();
    ID3D12Resource* const skin_b = Skin(L"b");
    CHECK(skin_b && skin_b != skin_a && PortApi::LoadGeneration() == load);
    const auto clean = [&](std::pair<int, ID3D12Resource*> from, std::pair<int, ID3D12Resource*> to) {
        size_t at = 0;
        while (at < seen.size() && seen[at] == from) ++at;
        const size_t turned = at;
        while (at < seen.size() && seen[at] == to) ++at;
        if (at != seen.size())
            printf("  frame %zu of %zu, %zu after the turn: %d indices, texture %s\n", at, seen.size(), at - turned,
                seen[at].first, seen[at].second == skin_a ? "a" : seen[at].second == skin_b ? "b" : seen[at].second ? "?" : "the game's");
        return turned && turned < seen.size() && at == seen.size();
    };
    CHECK(clean({ 30, skin_a }, { 60, skin_b }));
    const float stopped = Var(L"a", L"frames");
    CHECK(Var(L"a", L"drawn") > a_drawn && Var(L"b", L"drawn") > 2.f); // it computed during the rehearsal
    frame();
    CHECK(Var(L"a", L"frames") == stopped && Var(L"b", L"frames") > 3.f);
    CHECK(!PortApi::RunSectionByName(Section(L"a", L"body").c_str(), nullptr));

    // What the game puts into its table now gets B's, and gets the game's own back with both of them off.
    ID3D12Resource* const late = table.Texture(0x55556666);
    table.Write(20, late);
    CHECK(!table.Game(20));
    seen.clear();
    CHECK(Has(ask("pack disable " + packs.generation + " " + packs.index["Mods\\\\Role\\\\B"]), "\"ok\":true"));
    frame();
    CHECK(seen.back() == std::pair(0, (ID3D12Resource*)nullptr) && table.Game(20) && table.Game(4));
    table.Write(21, late);
    CHECK(table.Game(21));
    // Its textures go after a while and come back with it. So that is the longest a Mod is waited for.
    packs = list();
    int gone = 0;
    Watch(skin_b, &gone);
    CHECK(until([&] { return gone == 1 && !Skin(L"a") && !Skin(L"b"); }, 20000));
    seen.clear();
    CHECK(Has(ask("pack enable " + packs.generation + " " + packs.index["Mods\\\\Role\\\\A"]), "\"ok\":true"));
    frame();
    CHECK(Skin(L"a") && clean({ 0, nullptr }, { 30, Skin(L"a") }) && !table.Game(20) && !table.Game(21));

    // Needed by another one: refused, unless told otherwise.
    packs = list();
    CHECK(Has(ask("pack disable " + packs.generation + " " + packs.index["Mods\\\\Lib"]), "\"error\":\"required\""));
    CHECK(Has(ask("pack disable " + packs.generation + " " + packs.index["Mods\\\\Lib"] + " force"), "\"ok\":true"));
    {
        auto info = draw.Info();
        const float count = Var(L"lib", L"count");
        CHECK(PortApi::RunSectionByName(Section(L"user", L"u").c_str(), &info) && Var(L"lib", L"count") == count + 1.f);
    }

    // The choice outlives a load of the scripts, and the file can be read again.
    packs = list();
    change("Mods\\\\Role\\\\B", "Mods\\\\Role\\\\A");
    written = false;
    Reload(gpu);
    g_mod_textures.LoadTextureOverrides();
    CHECK(until([] { return Skin(L"b") && !g_tex_defer.Loading(); }));
    frame();
    for (const uint32_t slot : { 3, 9 }) table.Write(slot, skin); // as the game does in every frame
    written = true;
    frame();
    CHECK(seen.back() == std::pair(60, Skin(L"b")) && !Skin(L"a") && Var(L"a", L"drawn") == 0.f);
    std::ofstream(root / "mira-packs.ini", std::ios::binary) << "[packs]\noff = Mods/Role\non = Mods/Role/A\n";
    CHECK(Has(ask("settings packs"), "\"read\":[\"packs\"]"));
    CHECK(until([&] { return seen.back().first == 30; }, 400));

    // The costs, as a tool sees them: by stage, by Mod and the card's memory.
    CHECK(Has(ask("perf"), "\"frames\":0") && Mira::Perf::Sampling());
    for (int i = 0; i < 80; ++i) {
        frame();
        Sleep(10);
    }
    const std::string perf = ask("perf");
    CHECK(Has(perf, "\"path\":\"Mods\\\\Role\\\\A\"") && perf.find("\"usage\":null") == perf.npos);
    printf("  %s\n", perf.substr(0, 900).c_str());

    g_tex_defer.Stop();
    g_tex_replace.Stop();
    g_tex_gc.Stop();
    MiraDx12::Shutdown();
}
