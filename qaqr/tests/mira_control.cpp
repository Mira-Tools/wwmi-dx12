// The control channel of the engine in the add-on: a client on the pipe, and the Mods hidden and shown again.
#include "mira.h"
#define private public // the shadow of the descriptor heaps is written by ReShade's hooks alone
#include "../../reshade_addon/hooks/descriptor_shadow.h"
#undef private
#include "../../reshade_addon/hooks/stamp_ledger.h"
#include "../../reshade_addon/textures/mod_texture_store.h"
#include "../../reshade_addon/textures/tex_identity.h"
#include "../../reshade_addon/textures/tex_place.h"
#include <thread>

namespace {
struct Client {
    HANDLE pipe = INVALID_HANDLE_VALUE;
    bool Open()
    {
        const std::wstring name = L"\\\\.\\pipe\\XXMI.Control." + std::to_wstring(GetCurrentProcessId());
        pipe = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        DWORD mode = PIPE_READMODE_MESSAGE;
        return pipe != INVALID_HANDLE_VALUE && SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr);
    }
    std::string Ask(const std::string& words) const
    {
        const std::string request = "xxmi/1 t " + words;
        DWORD n = 0;
        std::string reply(70000, 0);
        if (!WriteFile(pipe, request.data(), (DWORD)request.size(), &n, nullptr) ||
            !ReadFile(pipe, reply.data(), (DWORD)reply.size(), &n, nullptr))
            return "no reply, error " + std::to_string(GetLastError());
        reply.resize(n);
        return reply;
    }
};

// Asks on a thread of its own while frames go on, as a tool beside the game does.
std::string Ask(Gpu& gpu, const Client& client, const std::string& words)
{
    std::string reply;
    std::atomic<bool> done{ false };
    std::thread asker([&] {
        reply = client.Ask(words);
        done = true;
    });
    for (int i = 0; i < 4000 && !done; ++i) {
        Frame(gpu);
        Sleep(1);
    }
    asker.join();
    return reply;
}

bool Has(const std::string& reply, std::string_view what)
{
    if (reply.find(what) != reply.npos) return true;
    printf("  no %.*s in %s\n", (int)what.size(), what.data(), reply.c_str());
    return false;
}

float Var(const wchar_t* name)
{
    return PortApi::GetVarNs(L"mod", name, -1.f);
}

// The game's descriptors: a view of each texture where it was created, copied into the table that draws go through.
struct Table {
    Gpu& gpu;
    ComPtr<ID3D12DescriptorHeap> views, table;
    std::vector<ComPtr<ID3D12Resource>> textures;
    UINT step;

    explicit Table(Gpu& g)
        : gpu(g),
          step(g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV))
    {
        const D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64 };
        REQUIRE(SUCCEEDED(g.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&views))));
        REQUIRE(SUCCEEDED(g.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&table))));
    }
    D3D12_CPU_DESCRIPTOR_HANDLE At(ID3D12DescriptorHeap* heap, uint32_t slot) const
    {
        return { heap->GetCPUDescriptorHandleForHeapStart().ptr + (SIZE_T)slot * step };
    }
    ID3D12Resource* Texture(uint32_t hash)
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = rd.Height = 64;
        rd.DepthOrArraySize = rd.MipLevels = rd.SampleDesc.Count = 1;
        rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        ComPtr<ID3D12Resource> res;
        REQUIRE(SUCCEEDED(gpu.device->CreateCommittedResource(
            &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&res))));
        const uint64_t handle = reinterpret_cast<uint64_t>(res.Get());
        g_tex_identity.Insert(handle, { 64, 64, (uint32_t)rd.Format, 1, 1, true });
        g_tex_identity.SetHash(handle, hash);
        textures.push_back(res);
        return res.Get();
    }
    // As DescriptorShadow::ViewCreated and DescriptorsWritten.
    void Write(uint32_t slot, ID3D12Resource* res)
    {
        gpu.device->CreateShaderResourceView(res, nullptr, At(views.Get(), slot));
        gpu.device->CopyDescriptorsSimple(
            1, At(table.Get(), slot), At(views.Get(), slot), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const uint64_t view = At(views.Get(), slot).ptr;
        const uint64_t heap = reinterpret_cast<uint64_t>(table.Get());
        g_descriptors.views_.init(gpu.device.Get());
        g_descriptors.views_.put(view, { 0, res, 0, true, 0, view });
        FlatHeapMap::set_at(FlatHeapMap::at(g_descriptors.heaps_.enter(heap), slot), view,
            g_descriptors.views_.current_seq(), g_frame_id, 1, nullptr);
        const ModSetStepScope set_scope;
        g_tex_place.Swap(gpu.device.Get(), heap, slot, res);
    }
    bool Same(D3D12_CPU_DESCRIPTOR_HANDLE a, D3D12_CPU_DESCRIPTOR_HANDLE b) const
    {
        return !memcmp(reinterpret_cast<const void*>(a.ptr), reinterpret_cast<const void*>(b.ptr), step);
    }
    bool Game(uint32_t slot) const { return Same(At(table.Get(), slot), At(views.Get(), slot)); }
    bool Mod(uint32_t slot) const
    {
        ModTextureStore::Entry e;
        return g_mod_textures.EntryAt(0, &e) && Same(At(table.Get(), slot), e.srv);
    }
};

std::string Dds()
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
    return std::string(reinterpret_cast<const char*>(h), sizeof h) + std::string(16 * 16 * 4, '\x7f');
}
} // namespace

void TestControl()
{
    Gpu gpu;
    Scripts(gpu, "control",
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
[Present]
$frames = $frames + 1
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
)" },
            { "Mods/skin.dds", Dds() } });
    FakeDevice fake(gpu.device.Get());
    g_mod_textures.Init(fake.Api());
    g_mod_textures.LoadTextureOverrides();
    for (int i = 0; i < 5; ++i) Frame(gpu);
    CHECK(Var(L"frames") >= 4.f && Var(L"seen") > 0.f);

    Client client;
    REQUIRE(client.Open());
    CHECK(Has(Ask(gpu, client, "status"), "\"dx12\""));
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

    // A redraw for a generated frame is none of the modules' business.
    const float time = Var(L"seen");
    PortApi::PresentRedraw();
    CHECK(Var(L"seen") == time);
    MiraDx12::Shutdown();
}
