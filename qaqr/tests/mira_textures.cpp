// Mod textures whose files are the same: one texture on the card for all of them, which goes down, up and out for all of
// them at once, by the one that is on screen. The loader, the collector and the replacer are the add-on's own.
#include "mira_table.h"
#include "../../reshade_addon/addon/settings.h"
#include "../../reshade_addon/migoto/port_toggles.h"
#include "../../reshade_addon/migoto/same_files.h"
#include "../../reshade_addon/textures/tex_budget.h"
#include "../../reshade_addon/textures/tex_defer.h"
#include "../../reshade_addon/textures/tex_gc.h"
#include "../../reshade_addon/textures/tex_replace.h"
#include "../../reshade_addon/textures/tex_toggles.h"
#include <chrono>
#include <map>

namespace MigotoPort {
void FlushPendingUploads(ID3D12GraphicsCommandList* cl);
}

namespace {
// `side` x `side` of blocks of `block` bytes with every mip, in a DXGI format; `seed` makes the content.
std::string Dds(unsigned side, unsigned format, unsigned block, unsigned seed)
{
    uint32_t h[37] = { 0x20534444, 124, 0x2100f, side, side, 0, 0 };
    unsigned mips = 0;
    size_t bytes = 0;
    for (unsigned s = side; s; s /= 2, ++mips) bytes += (size_t)((s + 3) / 4) * ((s + 3) / 4) * block;
    h[7] = mips;
    h[19] = 32;
    h[20] = 4;
    h[21] = 0x30315844; // DX10
    h[27] = 0x401008;
    h[32] = format;
    h[33] = 3;
    h[35] = 1;
    std::string out(reinterpret_cast<const char*>(h), sizeof h);
    out.resize(sizeof h + bytes);
    auto* const words = reinterpret_cast<uint32_t*>(out.data() + sizeof h);
    for (size_t i = 0; i < bytes / 4; ++i) words[i] = (uint32_t)((i / 1024 + seed) * 2654435761u);
    return out;
}

void Put(const std::filesystem::path& file, const std::string& bytes)
{
    std::filesystem::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << bytes;
}

std::map<std::wstring, ID3D12Resource*> Held() // by every [Resource] that holds one; asks for none
{
    std::map<std::wstring, ID3D12Resource*> out;
    PortApi::ForEachCustomResource(
        [](const wchar_t* name, const wchar_t*, int, bool, ID3D12Resource* res, void* user) {
            if (res) (*static_cast<std::map<std::wstring, ID3D12Resource*>*>(user))[name] = res;
        },
        &out);
    return out;
}

ID3D12Resource* Of(const wchar_t* ns, const wchar_t* name)
{
    const auto held = Held();
    const auto at = held.find(std::wstring(L"resource\\") + ns + L"\\" + name);
    return at == held.end() ? nullptr : at->second;
}

struct Drawn {
    const wchar_t* ns;
    std::vector<const wchar_t*> parts;
};

// A frame in which these sections bind their textures to draws. The collector takes what was not drawn for 250 ms for
// gone, which a busy computer can take for the rest of the frame: the draws come last.
void Step(Gpu& gpu, const std::vector<Drawn>& drawn)
{
    gpu.Begin();
    MigotoPort::FlushPendingUploads(gpu.list.Get());
    gpu.Submit();
    Frame(gpu);
    const PortApi::ModDraw draw{ true, 300, 0, 0, 1, 0, true };
    for (const Drawn& d : drawn)
        for (const wchar_t* const part : d.parts) {
            auto info = draw.Info();
            REQUIRE(PortApi::RunSectionByName(Section(d.ns, part).c_str(), &info));
            PortApi::RunPendingPost();
        }
    g_mod_textures.SubstantiateWclResources();
    g_tex_replace.Tick(gpu.queue.Get());
    g_tex_budget.Tick();
    g_tex_encoder.Tick();
}

template <typename Until> bool Run(Gpu& gpu, double seconds, const std::vector<Drawn>& drawn, Until&& until)
{
    const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    for (;;) {
        Step(gpu, drawn);
        if (until()) return true;
        if (std::chrono::steady_clock::now() > end) return false;
        Sleep(4);
    }
}

bool Settled()
{
    return !g_tex_defer.Loading() && !g_tex_replace.Busy();
}

UINT64 WidthOf(ID3D12Resource* res)
{
    return res ? res->GetDesc().Width : 0;
}

constexpr unsigned kBc1 = 71;
constexpr unsigned kBc7 = 98;
} // namespace

void TestTextures()
{
    Gpu gpu;
    const auto root = Scripts(gpu, "textures",
        { { "d3dx.ini", "[System]\ncheck_foreground_window = 0\nconfig_initialization_delay = 0\n"
                        "[Include]\ninclude_recursive = Mods\n" },
            { "Mods/one/mod.ini", R"(namespace = one
[TextureOverrideA]
hash = 11110001
ps-t5 = ResourceA
ps-t5 = null
[TextureOverrideB]
hash = 11110002
ps-t5 = ResourceB
ps-t5 = null
[TextureOverrideOthers]
hash = 11110003
ps-t5 = ResourceOtherByte
ps-t5 = ResourceOtherSpace
ps-t5 = ResourceWritten
ps-t5 = null
[CommandListKeep]
ResourceKept = ref ResourceB
[CommandListWrite]
ResourceWritten = copy ResourceOtherByte
[ResourceKept]
[ResourceA]
filename = a.dds
[ResourceB]
filename = b.dds
[ResourceOtherByte]
filename = other.dds
[ResourceOtherSpace]
filename = a.dds
color_space = srgb
[ResourceWritten]
filename = b.dds
)" },
            { "Mods/two/mod.ini", R"(namespace = two
[TextureOverrideA]
hash = 22220001
ps-t5 = ResourceA
ps-t5 = null
[ResourceA]
filename = c.dds
)" } });
    FakeApi fake(gpu.device.Get());
    g_mod_textures.Init(fake.Device());
    g_mod_textures.LoadTextureOverrides();
    const std::string same = Dds(2048, kBc1, 8, 1);
    std::string other = same;
    other[5000] ^= 1; // between the pieces that tell most files apart
    Put(root / "Mods/one/a.dds", same);
    Put(root / "Mods/one/b.dds", same);
    Put(root / "Mods/two/c.dds", same);
    Put(root / "Mods/one/other.dds", other);
    g_settings.background_loading = true;
    g_settings.tex_mod_budget = kTexBudgetBalanced;
    g_settings.tex_vram_cap_mb = 0;
    g_settings.tex_watch_ms = 200;
    g_tex_defer.Start();
    for (int i = 0; i < 3; ++i) Frame(gpu); // the Mods are read

    const std::vector<Drawn> all{ { L"one", { L"a", L"b", L"others" } }, { L"two", { L"a" } } };
    const std::vector<Drawn> only_b{ { L"one", { L"b" } } };
    const auto six = [] { return Held().size() == 6 && Settled(); };

    // Loaded: the three with one content hold one texture, and nobody else does.
    REQUIRE(Run(gpu, 20, all, six));
    const unsigned compared = MigotoPort::g_same_files.Compared();
    CHECK(compared >= 3);
    ID3D12Resource* const shared = Of(L"one", L"a");
    CHECK(shared && Of(L"one", L"b") == shared && Of(L"two", L"a") == shared);
    for (const wchar_t* const name : { L"otherbyte", L"otherspace", L"written" }) {
        ID3D12Resource* const own = Of(L"one", name);
        CHECK(own && own != shared);
        for (const auto& [fq, res] : Held()) CHECK(res != own || fq.ends_with(name));
    }
    PortApi::SharedTextureTotals totals = PortApi::SharedTexturesNow();
    CHECK(totals.sections == 3 && totals.textures == 1 && totals.saved >= 2 * same.size());
    std::vector<PortApi::LoadedTexture> loaded;
    PortApi::LoadedTexturesAll(loaded);
    CHECK(loaded.size() == 4);
    for (const PortApi::LoadedTexture& t : loaded) {
        CHECK(t.namespaces.size() == (t.dx12 == shared ? 2 : 1));
        t.res->Release();
    }

    // Short of memory: what is off the screen goes, and one of those that share it keeps it there.
    int gone = 0;
    int others_gone = 0;
    Watch(shared, &gone);
    Watch(Of(L"one", L"otherbyte"), &others_gone);
    g_settings.tex_vram_cap_mb = 1;
    // All three, which take a pass or two: what was bound last in a slow frame counts as drawn a little longer.
    CHECK(Run(gpu, 8, only_b,
        [&] { return others_gone == 1 && !Of(L"one", L"otherspace") && !Of(L"one", L"written"); }));
    CHECK(!gone && Of(L"one", L"a") == shared && Of(L"one", L"b") == shared);
    CHECK(!Of(L"one", L"otherspace") && !Of(L"one", L"written"));
    // ... then it is made smaller, for all of them, ...
    CHECK(Run(gpu, 8, only_b, [&] { return gone == 1; }));
    ID3D12Resource* half = Of(L"one", L"b");
    CHECK(WidthOf(half) == 1024 && Of(L"one", L"a") == half && Of(L"two", L"a") == half);
    // ... full size again with room for it, ...
    g_settings.tex_vram_cap_mb = 0;
    Watch(half, &gone);
    CHECK(Run(gpu, 15, only_b, [&] { return gone == 2; }));
    ID3D12Resource* const full = Of(L"one", L"b");
    CHECK(WidthOf(full) == 2048 && Of(L"one", L"a") == full && Of(L"two", L"a") == full);
    // ... and it goes once none of them is drawn.
    Watch(full, &gone);
    g_settings.tex_vram_cap_mb = 1;
    CHECK(Run(gpu, 8, {}, [&] { return gone == 3; }));
    CHECK(!Of(L"one", L"a") && !Of(L"one", L"b") && !Of(L"two", L"a") && !PortApi::SharedTexturesNow().textures);
    // It comes back with the first that is drawn, and the next one has it in the same frame.
    g_settings.tex_vram_cap_mb = 0;
    CHECK(Run(gpu, 8, only_b, [] { return Of(L"one", L"b") && Settled(); }));
    Step(gpu, { { L"two", { L"a" } } });
    CHECK(Of(L"two", L"a") == Of(L"one", L"b") && !Of(L"one", L"a"));

    // F10: still one, and no file is compared again.
    Reload(gpu);
    CHECK(Run(gpu, 20, all, six));
    CHECK(Of(L"one", L"a") && Of(L"one", L"a") == Of(L"one", L"b") && Of(L"one", L"a") == Of(L"two", L"a"));
    CHECK(Of(L"one", L"a") != Of(L"one", L"otherbyte") && MigotoPort::g_same_files.Compared() == compared);
    // Who shares it goes with it. Another that holds it by `ref` does not, as ever.
    loaded.clear();
    PortApi::LoadedTexturesAll(loaded);
    for (const PortApi::LoadedTexture& t : loaded) {
        if (t.dx12 == Of(L"one", L"a")) {
            CHECK(PortApi::HeldByRef({ { t.load.fq_name, t.res } }).empty());
            REQUIRE(PortApi::RunSectionByName(Section(L"one", L"keep").c_str(), nullptr));
            CHECK(PortApi::HeldByRef({ { t.load.fq_name, t.res } }).size() == 1);
        }
        t.res->Release();
    }
    // A file that is another one now is on its own.
    Put(root / "Mods/one/b.dds", other);
    Reload(gpu);
    CHECK(Run(gpu, 20, all, six));
    CHECK(Of(L"one", L"a") == Of(L"two", L"a") && Of(L"one", L"b") != Of(L"one", L"a"));
    CHECK(Of(L"one", L"b") == Of(L"one", L"otherbyte"));
    // Switched off: one each.
    MigotoPort::g_share_textures = false;
    Put(root / "Mods/one/b.dds", same);
    Reload(gpu);
    CHECK(Run(gpu, 20, all, six));
    std::map<ID3D12Resource*, int> each;
    for (const auto& [fq, res] : Held()) ++each[res];
    CHECK(each.size() == 6 && !PortApi::SharedTexturesNow().textures);
    MigotoPort::g_share_textures = true;

    // A budget for each mod: six textures of 22 MB are too much for the first. It makes one smaller that is its own, not
    // the one that the second mod has room for.
    std::string text = "namespace = one\n";
    for (int i = 0; i < 6; ++i) {
        const std::string n = std::to_string(i);
        Put(root / ("Mods/one/big" + n + ".dds"), Dds(4096, kBc7, 16, 100 + i));
        text += "[TextureOverrideT" + n + "]\nhash = 3333000" + n + "\nps-t5 = ResourceBig" + n +
            "\nps-t5 = null\n[ResourceBig" + n + "]\nfilename = big" + n + ".dds\n";
    }
    Put(root / "Mods/one/mod.ini", text);
    Put(root / "Mods/two/c.dds", Dds(4096, kBc7, 16, 100));
    g_settings.tex_mod_budget = kTexBudgetFirstSize + 3; // 128 MB
    Reload(gpu);
    const std::vector<Drawn> big{ { L"one", { L"t0", L"t1", L"t2", L"t3", L"t4", L"t5" } }, { L"two", { L"a" } } };
    const auto lowered = [] {
        int n = 0;
        for (const auto& [fq, res] : Held()) n += WidthOf(res) == 2048;
        return n;
    };
    CHECK(Run(gpu, 20, big, [&] { return lowered() != 0 && Settled(); }));
    CHECK(lowered() == 1 && WidthOf(Of(L"one", L"big0")) == 4096 && Of(L"one", L"big0") == Of(L"two", L"a"));
    g_tex_defer.Stop();
    g_tex_replace.Stop();
    g_tex_gc.Stop();
    MiraDx12::Shutdown();
}
