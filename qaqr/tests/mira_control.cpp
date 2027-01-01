// The control channel of the engine in the add-on: a client on the pipe, and the Mods hidden and shown again.
#include "mira_table.h"

namespace {
float Var(const wchar_t* name)
{
    return PortApi::GetVarNs(L"mod", name, -1.f);
}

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

// Settings files that are read again at a tool's request, without the scripts.
void Settings(Gpu& gpu, const Client& client, const std::filesystem::path& root)
{
    const auto save = [&](const char* name, std::string_view text) {
        std::ofstream(root / name, std::ios::binary) << text;
    };
    const auto ask = [&](const char* names) { return Ask(gpu, client, std::string("settings") + names); };
    const unsigned generation = PortApi::LoadGeneration();
    // No script has a sound or a video, so nobody has looked for mira-media.ini yet.
    CHECK(Has(ask(""), R"("read":["media"],"unchanged":["camera","match","packs","stage"],"failed":[],"reload":false)"));
    CHECK(Has(ask(""), R"("read":[],"unchanged":["camera","match","media","packs","stage"],"failed":[],"reload":false)"));
    for (const char* const of_direct3d_11 : { " display", " video", " game" }) // and this program is not the game
        CHECK(Has(ask(of_direct3d_11), "\"error\":\"not_found\""));

    save("mira-camera.ini", "[camera]\nenabled=on\n");
    save("mira-stage.ini", "[stage]\nenabled=on\n");
    save("mira-media.ini", "[Audio]\nvolume=0.5\n");
    CHECK(Has(ask(" camera"), R"("read":["camera"],"unchanged":[])"));
    CHECK(Has(ask(""), R"("read":["media","stage"],"unchanged":["camera","match","packs"])"));
    CHECK(Has(Ask(gpu, client, "camera"), "\"enabled\":true") && Has(Ask(gpu, client, "motion"), "\"enabled\":true"));
    CHECK(Has(Ask(gpu, client, "camera on"), "\"error\":\"unavailable\"")); // there is no game to look at
    save("mira-camera.ini", "[camera]\nenabled=on\n\nfov=x\n");
    CHECK(Has(ask(" camera"), R"("failed":[{"file":"mira-camera.ini","line":4,)"));
    CHECK(Has(Ask(gpu, client, "camera"), "\"enabled\":true")); // the ones before stay
    save("mira-camera.ini", "[camera]\nenabled=off\n");
    save("mira-stage.ini", "[stage]\nenabled=off\n");
    CHECK(Has(ask(""), R"("read":["camera","stage"],"unchanged":["match","media","packs"],"failed":[])"));
    CHECK(Has(Ask(gpu, client, "camera"), "\"enabled\":false") && Has(Ask(gpu, client, "motion"), "\"enabled\":false"));
    CHECK(PortApi::LoadGeneration() == generation);
}
} // namespace

void TestControl()
{
    Gpu gpu;
    const auto root = Scripts(gpu, "control",
        { { "d3dx.ini", R"([System]
check_foreground_window = 0
config_initialization_delay = 0
[Include]
include = Mods\mod.ini
)" },
            { "Mods/mod.ini", R"(namespace = mod
[Constants]
global $frames = 0
global $drawn = 0
global $dispatched = 0
global $seen = 0
global $swap = 0
global persist $kept = 0
[Present]
$frames = $frames + 1
if $frames == 2
    $kept = 7
endif
$seen = time
[TextureOverridePart]
hash = 11112222
match_first_index = 0
match_index_count = 300
$drawn = $drawn + 1
[TextureOverrideBuffer]
hash = 33334444
$dispatched = $dispatched + 1
[TextureOverrideSkin]
hash = 55556666
this = ResourceSkin
[ResourceSkin]
filename = skin.dds
[TextureOverrideSwapped]
hash = 12344321
if $swap > 1
    this = ResourceSkin
else if !$swap
    this = ResourceOther
endif
[ResourceOther]
filename = other.dds
[TextureOverrideGate]
hash = 43211234
if ps == 2.5 && $swap
    $seen = 0
endif
)" },
            { "Mods/skin.dds", Dds(0x7f) }, { "Mods/other.dds", Dds(0x3f) } });
    FakeApi fake(gpu.device.Get());
    g_mod_textures.Init(fake.Device());
    g_mod_textures.LoadTextureOverrides();
    for (int i = 0; i < 5; ++i) Frame(gpu);
    CHECK(Var(L"frames") >= 4.f && Var(L"seen") > 0.f);

    Client client;
    REQUIRE(client.Open());
    const std::string status = Ask(gpu, client, "status");
    for (const char* const feature :
        { "\"dx12\"", "\"camera\"", "\"matches\"", "\"matches_forget\"", "\"motion\"", "\"settings\"", "\"pack\"",
            "\"perf\"", "\"values\"", "\"diagnostics\"" })
        CHECK(Has(status, feature));
    CHECK(status.find("\"game\"") == status.npos && Has(Ask(gpu, client, "game"), "unknown_command"));
    CHECK(Has(Ask(gpu, client, "motion"), "\"enabled\":false")); // no mira-stage.ini
    CHECK(Has(Ask(gpu, client, "camera"), "\"enabled\":false"));
    CHECK(Has(Ask(gpu, client, "camera on"), "\"error\":\"unsupported\"")); // no mira-camera.ini
    const std::string dx12 = Ask(gpu, client, "dx12");
    CHECK(Has(dx12, "\"ok\":true") && Has(dx12, "\"build\":\"") && Has(dx12, "\"frameGeneration\":false"));

    const PortApi::ModDraw draw{ true, 300, 0, 0, 1, 0, true };
    const std::wstring part = Section(L"mod", L"part");
    const auto run = [&] {
        auto info = draw.Info();
        const bool ran = PortApi::RunSectionByName(part.c_str(), &info);
        const int count = PortApi::DispatchTextureOverride(0x33334444, &info);
        PortApi::RunPendingPost();
        return ran + count;
    };
    CHECK(run() == 2 && Var(L"drawn") == 1.f && Var(L"dispatched") == 1.f);

    // Two slots hold the texture that the Mod replaces, a third one a texture that it does not.
    Table table(gpu);
    ID3D12Resource* const skin = table.Texture(0x55556666);
    table.Write(3, skin);
    table.Write(9, skin);
    table.Write(4, table.Texture(0x77778888));
    Frame(gpu);
    {
        const ModSetStepScope set_scope;
        g_mod_textures.SubstantiateWclResources();
        g_tex_place.RetryMissed("the mod texture is there");
    }
    table.Write(3, skin);
    table.Write(9, skin);
    CHECK(table.Mod(3) && table.Mod(9) && table.Game(4));

    CHECK(Has(Ask(gpu, client, "mods hide"), "\"hidden\":true"));
    Frame(gpu);
    CHECK(MiraDx12::Hidden() && !PortApi::HideUiUidEnabled());
    const float frames = Var(L"frames");
    CHECK(run() == 0 && Var(L"drawn") == 1.f && Var(L"dispatched") == 1.f);
    CHECK(table.Game(3) && table.Game(9) && table.Game(4));
    // The game goes on: a slot is given to another texture, and a texture that the Mod replaces arrives.
    table.Write(9, table.Texture(0x9999AAAA));
    ID3D12Resource* const late = table.Texture(0x55556666);
    table.Write(20, late);
    table.Write(21, late);
    CHECK(table.Game(9) && table.Game(20) && table.Game(21));
    Frame(gpu);
    CHECK(Var(L"frames") == frames + 1.f); // [Present] goes on, as on Direct3D 11
    CHECK(Has(Ask(gpu, client, "status"), "\"hidden\":true")); // and so does the channel

    CHECK(Has(Ask(gpu, client, "mods show"), "\"hidden\":false"));
    Frame(gpu);
    CHECK(!MiraDx12::Hidden() && run() == 2 && Var(L"drawn") == 2.f);
    CHECK(table.Mod(3) && table.Game(9) && table.Mod(20) && table.Mod(21) && table.Game(4));

    // The text of the scripts is gone by now, and the conditions are steps. What the add-on asks of both is answered.
    CHECK(PortApi::SectionReadsPipelineState(Section(L"mod", L"gate").c_str()));
    CHECK(!PortApi::SectionReadsPipelineState(Section(L"mod", L"swapped").c_str()));
    wchar_t space[64]{};
    CHECK(PortApi::NamespaceForIni((root / "Mods/mod.ini").c_str(), space, std::size(space)) && !wcscmp(space, L"mod"));
    std::vector<const float*> read;
    PortApi::ForEachTextureRuleVar(
        [](uint32_t hash, const wchar_t*, const float* var, void* user) {
            if (hash == 0x12344321) static_cast<std::vector<const float*>*>(user)->push_back(var);
        },
        &read);
    CHECK(read.size() == 1 && read[0] == PortApi::VarSlotNs(L"mod", L"swap"));
    const auto chosen = [&](float swap) {
        PortApi::SetVarNs(L"mod", L"swap", swap);
        bool keep = false;
        ID3D12Resource* const first = PortApi::SelectTextureOverride(0x12344321, &keep);
        CHECK(keep && PortApi::SelectTextureOverride(0x12344321, &keep) == first);
        return first;
    };
    ID3D12Resource* const other = chosen(0.f);
    CHECK(other && chosen(2.f) && chosen(2.f) != other && !chosen(1.f) && chosen(0.f) == other);

    // A variable that the scripts themselves changed is kept like one that a key changed.
    PortApi::SaveSettingsOnExit();
    std::ifstream saved(root / "d3dx_user.ini");
    CHECK(Has(std::string((std::istreambuf_iterator<char>(saved)), {}), "$\\mod\\kept = 7"));

    Settings(gpu, client, root);

    // A redraw for a generated frame is none of the modules' business.
    const float time = Var(L"seen");
    PortApi::PresentRedraw();
    CHECK(Var(L"seen") == time);
    MiraDx12::Shutdown();
}
