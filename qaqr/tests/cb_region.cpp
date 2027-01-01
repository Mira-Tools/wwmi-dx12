// `cs-cb0 = ref ResourceFoo->Region($offset, $size)` and the same at a draw's vs and ps: part of a buffer bound as a
// constant buffer, through the actual ini parser and executors, on WARP.
#include "globals.h"
#include "port_api.h"
#include "../../reshade_addon/core/gpu_progress.h"
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>

using Microsoft::WRL::ComPtr;

static ComPtr<ID3D12Resource> ReadbackBuffer(ID3D12Device* device, UINT64 bytes)
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = bytes;
    rd.Height = rd.DepthOrArraySize = rd.MipLevels = rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> r;
    assert(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr, IID_PPV_ARGS(&r))));
    return r;
}

void TestConstantBufferRegions()
{
    namespace fs = std::filesystem;
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> cl;
    ComPtr<ID3D12Fence> fence;
    D3D12_COMMAND_QUEUE_DESC qd{};
    assert(SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))));
    assert(SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))));
    assert(SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))));
    assert(SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))));
    assert(SUCCEEDED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&allocator))));
    assert(SUCCEEDED(device->CreateCommandList(0, qd.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&cl))));
    assert(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));

    const auto root = fs::absolute("build_addon/compat-region");
    fs::create_directories(root);
    std::ofstream(root / "d3dx.ini") << "[Logging]\nshow_warnings = 0\n[System]\nskip_early_includes_load = 0\n"
        "[Include]\ninclude = region.ini\n";
    {
        std::ofstream ini(root / "region.ini");
        ini << "[Constants]\nglobal $offset = 256\nglobal $size = 256\n"
               "[ResourceFoo]\ntype = Buffer\nformat = R32G32B32A32_FLOAT\narray = 64\ndata = R32_FLOAT";
        for (int i = 0; i < 256; ++i) ini << ' ' << i + 1;
        ini << "\n[ResourceOutRW]\ntype = RWBuffer\nformat = R32G32B32A32_FLOAT\narray = 8\n"
               "[ResourceTarget]\ntype = Texture2D\nformat = R32G32B32A32_FLOAT\nwidth = 64\nheight = 4\nmips = 1\n"
               "array = 1\nmsaa = 1\nbind_flags = render_target shader_resource\n"
               "[CustomShaderCompute]\ncs = region.hlsl\ncs-cb0 = ref ResourceFoo->Region($offset, $size)\n"
               "cs-u0 = ResourceOutRW\ndispatch = 1, 1, 1\npost cs-cb0 = null\npost cs-u0 = null\n"
               "[CustomShaderDraw]\nvs = region.hlsl\nps = region.hlsl\ntopology = triangle_list\ncull = none\n"
               "run = BuiltInCommandListUnbindAllRenderTargets\no0 = set_viewport ResourceTarget\n"
               "vs-cb0 = ref ResourceFoo->Region($offset * 2, $size)\nps-cb0 = ref ResourceFoo->Region($offset * 3, 256)\n"
               "draw = 3, 0\npost vs-cb0 = null\npost ps-cb0 = null\n"
               "[Present]\nrun = CustomShaderCompute\nrun = CustomShaderDraw\n";
    }
    std::ofstream(root / "region.hlsl") << R"(cbuffer Part : register(b0) { float4 v[32]; };
#ifdef COMPUTE_SHADER
RWBuffer<float4> Out : register(u0);
[numthreads(1, 1, 1)] void main() { Out[0] = v[0]; Out[1] = v[15]; Out[2] = v[16]; }
#endif
#ifdef VERTEX_SHADER
void main(uint id : SV_VertexID, out float4 p : SV_Position, out nointerpolation float4 t : TEXCOORD0)
{ p = float4(id == 1 ? 3 : -1, id == 2 ? 3 : -1, 0, 1); t = v[1]; }
#endif
#ifdef PIXEL_SHADER
float4 main(float4 p : SV_Position, nointerpolation float4 t : TEXCOORD0) : SV_Target { return float4(t.xy, v[2].xy); }
#endif
)";
    assert(PortApi::Load(root.c_str()));
    PortApi::SetFrameContext(device.Get(), cl.Get(), queue.Get(), 640, 360, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN,
        nullptr, D3D12_RESOURCE_STATE_COMMON, nullptr);
    ID3D12CommandQueue* queues[] = { queue.Get() };
    GpuProgressTick(device.Get(), queues, 1); // from here on, what the list uses stays until the queue has run it
    // The first frame ends in the engine's own delayed reload, which makes every resource anew: that frame's list is
    // dropped, and the next is the one looked at.
    while (!G->gConfigInitialized) {
        PortApi::PresentPre();
        PortApi::PresentPost();
    }
    ComPtr<ID3D12CommandAllocator> dropped_allocator = allocator;
    ComPtr<ID3D12GraphicsCommandList> dropped = cl;
    assert(SUCCEEDED(dropped->Close()));
    assert(SUCCEEDED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&allocator))));
    assert(SUCCEEDED(device->CreateCommandList(0, qd.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&cl))));
    PortApi::SetFrameContext(device.Get(), cl.Get(), queue.Get(), 640, 360, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN,
        nullptr, D3D12_RESOURCE_STATE_COMMON, nullptr);
    PortApi::PresentPre();
    PortApi::PresentPost();

    ID3D12Resource* const out = PortApi::FindCustomResource(L"resource\\region.ini\\outrw");
    ID3D12Resource* const target = PortApi::FindCustomResource(L"resource\\region.ini\\target");
    assert(out && target);
    auto buffer = ReadbackBuffer(device.Get(), 256);
    auto pixels = ReadbackBuffer(device.Get(), 4096);
    const auto to_copy = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES from) {
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, D3D12_RESOURCE_STATE_COPY_SOURCE };
        cl->ResourceBarrier(1, &b);
    };
    to_copy(out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    to_copy(target, D3D12_RESOURCE_STATE_RENDER_TARGET);
    cl->CopyBufferRegion(buffer.Get(), 0, out, 0, 48);
    D3D12_TEXTURE_COPY_LOCATION src{ target, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
    D3D12_TEXTURE_COPY_LOCATION dst{ pixels.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
    dst.PlacedFootprint.Footprint = { DXGI_FORMAT_R32G32B32A32_FLOAT, 64, 4, 1, 1024 };
    cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    assert(SUCCEEDED(cl->Close()));
    ID3D12CommandList* lists[] = { cl.Get() };
    queue->ExecuteCommandLists(1, lists);
    assert(SUCCEEDED(queue->Signal(fence.Get(), 1)));
    assert(SUCCEEDED(fence->SetEventOnCompletion(1, nullptr)));
    assert(SUCCEEDED(device->GetDeviceRemovedReason()));

    const float* f = nullptr;
    assert(SUCCEEDED(buffer->Map(0, nullptr, (void**)&f)));
    if (f[0] != 65.f || f[4] != 125.f || f[8] != 0.f)
        fprintf(stderr, "regions: read %g, %g and %g where 65, 125 and 0 were bound\n", f[0], f[4], f[8]);
    for (int k = 0; k < 4; ++k) {
        assert(f[k] == 65.f + k); // v[0] is the buffer's float 64
        assert(f[4 + k] == 125.f + k); // v[15], the window's last
        assert(f[8 + k] == 0.f); // past the window, though the buffer goes on
    }
    buffer->Unmap(0, nullptr);
    assert(SUCCEEDED(pixels->Map(0, nullptr, (void**)&f)));
    const float* const last = f + 3 * 256 + 63 * 4;
    for (const float* const p : { f, last }) {
        assert(p[0] == 133.f && p[1] == 134.f); // vs: v[1] of the window from byte 512
        assert(p[2] == 201.f && p[3] == 202.f); // ps: v[2] of the window from byte 768
    }
    pixels->Unmap(0, nullptr);
    PortApi::SetFrameContext(nullptr, nullptr, nullptr, 0, 0, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, nullptr,
        D3D12_RESOURCE_STATE_COMMON, nullptr);
    puts("Constant buffer regions at a dispatch, a vertex and a pixel shader passed.");
}
