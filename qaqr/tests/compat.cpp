// A console executable linked against the Release objects. No game, ReShade host or user INI needed.
#include "globals.h"
#include "HackerContext.h"
#include "HackerDevice.h"
#include "dx12_wrap.h"
#include "dx12_bridge.h"
#include "dx12_pipeline.h"
#include "dx12_buffer_range.h"
#include "store_readback.h"
#include "../../reshade_addon/core/gpu_progress.h"
#include "port_api.h"
#include "silent.h"
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>

using Microsoft::WRL::ComPtr;
using PortApi::ModDraw;

struct Recorder {
    PortApi::DrawInfo caller;
    ModDraw actual{};
    unsigned calls = 0;

    void DrawIndexedInstanced(UINT count, UINT instances, UINT start, INT base, UINT first)
    {
        actual = { true, count, start, base, instances, first, true };
        ++calls;
    }
    void DrawInstanced(UINT count, UINT instances, UINT start, UINT first)
    {
        actual = { false, count, start, 0, instances, first, true };
        ++calls;
    }
};

static void Draws()
{
    auto* ctx = MigotoPort::Context();
    const auto caller = ModDraw{ true, 120, 35, -4, 3, 7, true }.Info();
    assert((int)caller.first_vertex == -4 && caller.first_instance == 7 && caller.instance_count == 3);
    Recorder recorder{ caller };
    PortApi::SetDrawCallback([](const ModDraw& d, void* p) {
        auto* rec = static_cast<Recorder*>(p);
        d.ForSection(rec->caller).Issue(rec);
    }, &recorder);
    const auto& d = recorder.actual;
    for (const auto& cmd : { ModDraw{ true, 20952, 440283, 91623 }, ModDraw{ true, 23217, 461235, 91623 },
             ModDraw{ true, 34062, 148665, 32113 }, ModDraw{ true, 12, 0, -6 } }) {
        ctx->DrawIndexed(cmd.count, cmd.start, cmd.base_vertex);
        assert(d.indexed && d.count == cmd.count && d.start == cmd.start && d.base_vertex == cmd.base_vertex);
        assert(d.instance_count == 1 && d.start_instance == caller.first_instance);
    }
    ctx->DrawIndexedInstanced(18, 1, 23, -7, 0);
    assert(d.indexed && d.instance_count == 1 && d.start_instance == 0 && d.base_vertex == -7);
    ctx->DrawIndexedInstanced(120, 3, 35, -4, 7);
    assert(d.indexed && d.instance_count == 3 && d.start_instance == 7 && d.start == 35);
    ctx->Draw(6, 9);
    assert(!d.indexed && d.Info().vertex_count == 6 && d.Info().first_vertex == 9 && !d.Info().index_count);
    ctx->DrawInstanced(4, 6, 5, 2);
    assert(!d.indexed && d.count == 4 && d.start == 5 && d.instance_count == 6 && d.start_instance == 2);
    ctx->DrawInstanced(3, 0, 0, 0);
    assert(!d.indexed && !d.instance_count && !d.start_instance && recorder.calls == 9);
    PortApi::SetDrawCallback(nullptr, nullptr);
}

static void Readback()
{
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<ID3D12Device> device;
    assert(SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))));
    assert(SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))));
    assert(SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))));

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = 4096;
    rd.Height = rd.DepthOrArraySize = rd.MipLevels = rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> ring;
    assert(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ,
        nullptr, IID_PPV_ARGS(&ring))));
    void* data = nullptr;
    assert(SUCCEEDED(ring->Map(0, nullptr, &data)));
    const float xyz[] = { 1.25f, -2.5f, 9.0f };
    memset(data, 0, 4096);
    memcpy(static_cast<char*>(data) + 1024 + 12 * sizeof(float), xyz, sizeof xyz);
    ring->Unmap(0, nullptr);

    HackerContext shim;
    HackerDevice dev;
    auto* ctx = dev.GetPassThroughOrigContext1();
    assert(ctx && ctx == shim.GetPassThroughOrigContext1());
    MigotoPort::WrapBuffer cb;
    cb.dx12 = ring.Get();
    cb.gpu_va = ring->GetGPUVirtualAddress() + 1024;
    cb.desc.ByteWidth = 64;
    D3D11_MAPPED_SUBRESOURCE mapped{};
    for (UINT i = 0; i < 4; ++i) {
        auto* staging = shim.GetReadbackBuffer(4);
        const UINT left = (i == 3 ? 16 : 12 + i) * 4;
        D3D11_BOX box{ left, 0, 0, left + 4, 1, 1 };
        ctx->CopySubresourceRegion(staging, 0, 0, 0, 0, &cb, 0, &box);
        const HRESULT hr = ctx->Map(staging, 0, D3D11_MAP_READ, 0, &mapped);
        if (i == 3) {
            // Still inside the ring, outside the published CB. Never reuse the preceding value.
            assert(FAILED(hr) && !mapped.pData);
        } else {
            assert(SUCCEEDED(hr) && mapped.RowPitch == 4 && !memcmp(mapped.pData, xyz + i, 4));
            ctx->Unmap(staging, 0);
        }
    }
    D3D12_GPU_VIRTUAL_ADDRESS va = 0;
    UINT bytes = 0;
    assert(MigotoPort::BufferView(&cb, 48, va, bytes) && va == cb.gpu_va + 48 && bytes == 16);
    assert(!MigotoPort::BufferView(&cb, 64, va, bytes));

    // Exercise the actual GPU copy and a partial update. Start with the entire allocation cleared,
    // and verify every byte, including both sides of the 64-byte destination window.
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> cl;
    ComPtr<ID3D12Fence> fence;
    D3D12_COMMAND_QUEUE_DESC qd{};
    assert(SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))));
    assert(SUCCEEDED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&allocator))));
    assert(SUCCEEDED(device->CreateCommandList(0, qd.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&cl))));
    assert(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));
    ComPtr<ID3D12Resource> gpu, out;
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    assert(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr, IID_PPV_ARGS(&gpu))));
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    assert(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr, IID_PPV_ARGS(&out))));
    MigotoPort::Dx12Bridge bridge;
    bridge.device = device.Get();
    bridge.cl = cl.Get();
    bridge.queue = queue.Get();
    MigotoPort::SetDx12Bridge(bridge);
    MigotoPort::WrapBuffer dst;
    dst.dx12 = gpu.Get();
    dst.state = D3D12_RESOURCE_STATE_COPY_DEST;
    dst.desc.ByteWidth = 64;
    dst.gpu_va = gpu->GetGPUVirtualAddress() + 256;
    cb.state = D3D12_RESOURCE_STATE_GENERIC_READ;
    for (unsigned i = 0; i < 4096; i += 1024) cl->CopyBufferRegion(gpu.Get(), i, ring.Get(), 0, 1024);
    D3D11_BOX src{ 48, 0, 0, 60, 1, 1 };
    ctx->CopySubresourceRegion(&dst, 0, 8, 0, 0, &cb, 0, &src);
    ctx->CopySubresourceRegion(&dst, 0, 56, 0, 0, &cb, 0, &src); // out of range, must not copy
    D3D11_BOX patch{ 12, 0, 0, 16, 1, 1 };
    const float replacement = 3.5f;
    ctx->UpdateSubresource(&dst, 0, &patch, &replacement, 0, 0);
    MigotoPort::FlushPendingUploads(cl.Get());
    MigotoPort::TransitionResource(cl.Get(), &dst, D3D12_RESOURCE_STATE_COPY_SOURCE);
    cl->CopyResource(out.Get(), gpu.Get());
    D3D12_FEATURE_DATA_D3D12_OPTIONS3 caps{};
    const bool marks = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &caps, sizeof caps)) &&
        (caps.WriteBufferImmediateSupportFlags & D3D12_COMMAND_LIST_SUPPORT_FLAG_DIRECT);
    auto& store = MigotoPort::g_store_readback;
    auto* token = shim.GetReadbackBuffer(4);
    const wchar_t* command = L"store = $value, ResourceGpu, 3";
    store.Record(&dst, &patch, command);
    assert(FAILED(ctx->Map(token, 0, D3D11_MAP_READ, 0, &mapped)) && !mapped.pData);
    assert(SUCCEEDED(cl->Close()));
    ID3D12CommandList* lists[] = { cl.Get() };
    queue->ExecuteCommandLists(1, lists);
    assert(SUCCEEDED(queue->Signal(fence.Get(), 1)));
    assert(SUCCEEDED(fence->SetEventOnCompletion(1, nullptr)));
    if (marks) {
        ID3D12CommandQueue* queues[] = { queue.Get() };
        for (UINT i = 2; i <= 6; ++i) {
            GpuProgressTick(device.Get(), queues, 1);
            store.Tick();
            assert(SUCCEEDED(queue->Signal(fence.Get(), i)));
            assert(SUCCEEDED(fence->SetEventOnCompletion(i, nullptr)));
        }
        assert(SUCCEEDED(ctx->Map(token, 0, D3D11_MAP_READ, 0, &mapped)));
        assert(mapped.RowPitch == 4 && !memcmp(mapped.pData, &replacement, 4));
        ctx->Unmap(token, 0);
        // An invalidated view must not return its old value, even on a redraw.
        dst.desc.ByteWidth = 12;
        store.Record(&dst, &patch, command);
        assert(FAILED(ctx->Map(token, 0, D3D11_MAP_READ, 0, &mapped)) && !mapped.pData);
        puts("Deferred GPU store and expired buffer window passed.");
    } else {
        puts("Deferred GPU store unavailable on this WARP device.");
    }
    unsigned char expected[4096]{};
    memcpy(expected + 256 + 8, xyz, sizeof xyz);
    memcpy(expected + 256 + 12, &replacement, sizeof replacement);
    assert(SUCCEEDED(out->Map(0, nullptr, &data)));
    assert(!memcmp(data, expected, sizeof expected));
    out->Unmap(0, nullptr);
    MigotoPort::SetDx12Bridge({});
    dst.dx12 = nullptr;
    cb.dx12 = nullptr; // borrowed from ring
}

// Load an isolated include tree through the actual XXMI parser, without a game or any user INIs.
static void MenuAndUid(const wchar_t* starIni)
{
    namespace fs = std::filesystem;
    const auto root = fs::absolute("build_addon/compat-ini");
    fs::create_directories(root);
    std::ofstream(root / "d3dx.ini") << "[Logging]\nshow_warnings = 0\n[System]\nskip_early_includes_load = 0\n"
        "[Include]\ninclude = core.ini\ninclude = scale.ini\ninclude = ui.ini\n";
    if (starIni) {
        // Copy only the four regex sections into an isolated include, not the mod assets or commands.
        std::ifstream in(starIni);
        std::ofstream rule(root / "star.ini");
        assert(in && rule);
        bool keep = false;
        for (std::string line; std::getline(in, line);) {
            if (line.starts_with("[")) keep = line.starts_with("[ShaderRegexDeniaStarCoverage");
            if (keep) rule << line << '\n';
        }
        std::ofstream(root / "d3dx.ini", std::ios::app) << "include = star.ini\n";
    }
    std::ofstream(root / "core.ini") << "namespace = WWMIv1\n[Constants]\n"
        "global $in_character_menu = 0\nglobal $enable_mods = 1\n";
    std::ofstream(root / "scale.ini") << "namespace = Small\n[Constants]\nglobal $scale_preview_ui_seen = 0\n"
        "[ShaderOverrideSmallFormResonatorsScaleContext]\nhash = 7654079a282f280f\n"
        "allow_duplicate_hash = true\n$scale_preview_ui_seen = 1\n";
    std::ofstream(root / "ui.ini") << R"([Constants]
global $scale_preview_ui_seen = 0
global $UID = 1
global $menu = 1
global $friend = 1
global $right = 1
global $wright = 1
global $time = 1
[ShaderOverrideShared]
hash = 7654079a282f280f
allow_duplicate_hash = true
$scale_preview_ui_seen = 1
handling = skip
[ShaderOverrideUIDOFF]
hash = 27c40f8156ed5d63
if $UID == 1 && $\WWMIv1\enable_mods
    run = CustomShaderUIDOFF
endif
[CustomShaderUIDOFF]
ps = 225fe38faba0aaa7-ps_replace.txt
handling = skip
draw = from_caller
)";
    std::ofstream(root / "225fe38faba0aaa7-ps_replace.txt") <<
        "float4 main(float4 pos:SV_Position):SV_Target{return 0;}";
    PortApi::EnableShaderRegex(false, true);
    migoto_handle = GetModuleHandleW(nullptr); // host module for the redirected d3dx.ini
    assert(PortApi::Load(root.c_str()));
    PortApi::NoteCharacterMenu();
    assert(PortApi::GetVarNs(L"WWMIv1", L"in_character_menu", -1.f) == 1.f);
    assert(PortApi::GetVarNs(L"Small", L"scale_preview_ui_seen", -1.f) == 1.f);
    assert(PortApi::GetVarNs(L"ui.ini", L"scale_preview_ui_seen", -1.f) == 0.f);
    assert(PortApi::HideUiUidEnabled());
    assert(PortApi::SetVarNs(L"ui.ini", L"UID", 0.f) && !PortApi::HideUiUidEnabled());
    assert(PortApi::SetVarNs(L"ui.ini", L"UID", 1.f));
    assert(PortApi::SetVarNs(L"WWMIv1", L"enable_mods", 0.f) && !PortApi::HideUiUidEnabled());
    // A pipeline created while no INIs were loaded must still yield a non-null filter handle.
    PortApi::EngineScope engine;
    PortApi::SetBoundShader('p', 0x27c40f8156ed5d63ull);
    int handle = 0, mapped = 0;
    PortApi::BoundShaderFilter('p', nullptr, &handle, &mapped);
    assert(handle && mapped);
}

void TestRegexMask();

void TestStarQueue(const void* data, size_t size);

void TestConstantBufferRegions();
void TestOutlineScale();
void TestLookFile();

int wmain(int argc, wchar_t** argv)
{
    if (argc == 2 && !wcscmp(argv[1], L"regions")) { // the engine loads one ini root per process
        migoto_handle = GetModuleHandleW(nullptr);
        TestConstantBufferRegions();
        fflush(stdout);
        _Exit(0); // the engine's globals hold objects of a device that is gone by the time they are destroyed
    }
    TestRegexMask();
    Draws();
    Readback();
    MenuAndUid(argc == 3 ? argv[1] : nullptr);
    if (argc == 3) {
        assert(PortApi::StarCoverageFor(L"star.ini"));
        assert(!PortApi::StarCoverageFor(L"ui.ini"));
        std::ifstream stream(argv[2], std::ios::binary);
        std::vector<char> ps((std::istreambuf_iterator<char>(stream)), {});
        assert(!ps.empty());
        TestStarQueue(ps.data(), ps.size());
        PortApi::EnableShaderRegex(false);
        assert(!PortApi::StarCoverageFor(L"star.ini"));
        PortApi::EnableShaderRegex(true);
        assert(PortApi::StarCoverageFor(L"star.ini"));
    }
    TestOutlineScale();
    TestLookFile();
    puts("Preview and UID markers, DXIL mask, DX12 draw commands and WARP buffer readback, copy and update passed.");
}
