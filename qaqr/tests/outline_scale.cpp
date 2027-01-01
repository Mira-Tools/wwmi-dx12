// An outline vertex shader's push off the mesh scaled (RfxDxilScaleOffset): the patched shader passes the validator and
// moves the silhouette, and the motion it writes, by exactly that much. On WARP.
#include "../../reshade_addon/rabbitfx/rfx_dxil.h"
#include <d3d12.h>
#include <dxcapi.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {
const char kVs[] = "cbuffer C : register(b0) { float Push; };\n"
                   "void main(float3 p : ATTRIBUTE0, float4 n : ATTRIBUTE2, out float4 v : VELOCITY_PREV_POS0,\n"
                   "          out float4 o : SV_Position)\n"
                   "{ const float3 w = p + n.xyz * Push; o = float4(w, 1); v = float4(w * 2, 1); }\n";
const char kPs[] = "float4 main(nointerpolation float4 v : VELOCITY_PREV_POS0) : SV_Target0 { return float4(v.xyz, 7); }\n";

std::vector<uint8_t> Compile(const char* text, const wchar_t* target)
{
    static const DxcCreateInstanceProc create = reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(
        LoadLibraryW(std::filesystem::absolute("third_party/dxc/bin/x64/dxcompiler.dll").c_str()), "DxcCreateInstance"));
    assert(create);
    ComPtr<IDxcLibrary> lib;
    ComPtr<IDxcCompiler> dxc;
    ComPtr<IDxcBlobEncoding> in;
    ComPtr<IDxcOperationResult> r;
    ComPtr<IDxcBlob> out;
    HRESULT hr = E_FAIL;
    assert(SUCCEEDED(create(CLSID_DxcLibrary, IID_PPV_ARGS(&lib))));
    assert(SUCCEEDED(create(CLSID_DxcCompiler, IID_PPV_ARGS(&dxc))));
    assert(SUCCEEDED(lib->CreateBlobWithEncodingFromPinned(text, (UINT32)strlen(text), CP_UTF8, &in)));
    assert(SUCCEEDED(dxc->Compile(in.Get(), L"test", L"main", target, nullptr, 0, nullptr, 0, nullptr, &r)));
    assert(SUCCEEDED(r->GetStatus(&hr)) && SUCCEEDED(hr) && SUCCEEDED(r->GetResult(&out)));
    const auto* const p = static_cast<const uint8_t*>(out->GetBufferPointer());
    return { p, p + out->GetBufferSize() };
}

struct Seen {
    int left; // the first covered column
    float motion[3];
};

Seen Draw(ID3D12Device* device, ID3D12CommandQueue* queue, const std::vector<uint8_t>& vs, const std::vector<uint8_t>& ps)
{
    constexpr UINT kSide = 64;
    constexpr UINT kPitch = 1024;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> cl;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12DescriptorHeap> rtvs;
    ComPtr<ID3D12Resource> vertices;
    ComPtr<ID3D12Resource> target;
    ComPtr<ID3D12Resource> readback;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3DBlob> blob;
    const auto resource = [&](D3D12_HEAP_TYPE type, const D3D12_RESOURCE_DESC& rd, D3D12_RESOURCE_STATES state) {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = type;
        ComPtr<ID3D12Resource> r;
        assert(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&r))));
        return r;
    };
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = 4096;
    rd.Height = rd.DepthOrArraySize = rd.MipLevels = rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    vertices = resource(D3D12_HEAP_TYPE_UPLOAD, rd, D3D12_RESOURCE_STATE_GENERIC_READ);
    rd.Width = kPitch * kSide;
    readback = resource(D3D12_HEAP_TYPE_READBACK, rd, D3D12_RESOURCE_STATE_COPY_DEST);
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = rd.Height = kSide;
    rd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    target = resource(D3D12_HEAP_TYPE_DEFAULT, rd, D3D12_RESOURCE_STATE_RENDER_TARGET);

    const float v[3][7] = { { -1, -1, .25f, 1, 0, .5f, 0 }, { -1, 3, .25f, 1, 0, .5f, 0 }, { 3, -1, .25f, 1, 0, .5f, 0 } };
    void* map = nullptr;
    assert(SUCCEEDED(vertices->Map(0, nullptr, &map)));
    memcpy(map, v, sizeof v);
    vertices->Unmap(0, nullptr);

    D3D12_ROOT_PARAMETER rp{};
    rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp.Constants.Num32BitValues = 1;
    const D3D12_ROOT_SIGNATURE_DESC rsd{ 1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
    assert(SUCCEEDED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)));
    assert(SUCCEEDED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root))));
    const D3D12_INPUT_ELEMENT_DESC layout[] = {
        { "ATTRIBUTE", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
        { "ATTRIBUTE", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
    };
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root.Get();
    pd.VS = { vs.data(), vs.size() };
    pd.PS = { ps.data(), ps.size() };
    pd.InputLayout = { layout, 2 };
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = rd.Format;
    pd.SampleDesc.Count = 1;
    pd.SampleMask = ~0u;
    pd.RasterizerState = { D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE };
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = 15;
    assert(SUCCEEDED(device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso))));
    const D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1 };
    assert(SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvs))));
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(target.Get(), nullptr, rtv);
    assert(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))));
    assert(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), pso.Get(), IID_PPV_ARGS(&cl))));

    const float black[4] = {};
    const float push = .5f;
    const D3D12_VIEWPORT vp{ 0, 0, kSide, kSide, 0, 1 };
    const D3D12_RECT sc{ 0, 0, kSide, kSide };
    const D3D12_VERTEX_BUFFER_VIEW vb{ vertices->GetGPUVirtualAddress(), sizeof v, sizeof v[0] };
    cl->ClearRenderTargetView(rtv, black, 0, nullptr);
    cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    cl->RSSetViewports(1, &vp);
    cl->RSSetScissorRects(1, &sc);
    cl->SetGraphicsRootSignature(root.Get());
    cl->SetGraphicsRoot32BitConstants(0, 1, &push, 0);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl->IASetVertexBuffers(0, 1, &vb);
    cl->DrawInstanced(3, 1, 0, 0);
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = { target.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
    cl->ResourceBarrier(1, &b);
    const D3D12_TEXTURE_COPY_LOCATION src{ target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
    D3D12_TEXTURE_COPY_LOCATION dst{ readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
    dst.PlacedFootprint.Footprint = { rd.Format, kSide, kSide, 1, kPitch };
    cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    assert(SUCCEEDED(cl->Close()));
    ID3D12CommandList* lists[] = { cl.Get() };
    queue->ExecuteCommandLists(1, lists);
    assert(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));
    assert(SUCCEEDED(queue->Signal(fence.Get(), 1)) && SUCCEEDED(fence->SetEventOnCompletion(1, nullptr)));
    assert(SUCCEEDED(device->GetDeviceRemovedReason()));
    const float* px = nullptr;
    assert(SUCCEEDED(readback->Map(0, nullptr, (void**)&px)));
    const float* const row = px + (kSide - 1) * (kPitch / 4);
    Seen s{ 0, { row[(kSide - 1) * 4], row[(kSide - 1) * 4 + 1], row[(kSide - 1) * 4 + 2] } };
    while (s.left < (int)kSide && row[s.left * 4 + 3] != 7.f) ++s.left;
    readback->Unmap(0, nullptr);
    return s;
}
}

void TestOutlineScale()
{
    std::string why;
    assert(RfxDxilInit(std::filesystem::absolute("third_party/dxc/bin/x64").c_str(), why));
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    const D3D12_COMMAND_QUEUE_DESC qd{};
    assert(SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))));
    assert(SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))));
    assert(SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))));
    assert(SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))));
    const auto vs = Compile(kVs, L"vs_6_0");
    const auto ps = Compile(kPs, L"ps_6_0");
    const Seen own = Draw(device.Get(), queue.Get(), vs, ps);
    assert(own.left == 16 && own.motion[0] == -1.f && own.motion[2] == 1.f); // a push of 0.5 on a triangle from -1
    for (const float scale : { 0.f, .25f, .5f, 1.f, 1.75f, 3.f }) {
        RfxDxilResult r;
        const bool ok = RfxDxilScaleOffset(vs.data(), vs.size(), scale, r);
        if (!ok) printf("%s\n", r.why.c_str());
        assert(ok && !r.code.empty());
        const Seen s = Draw(device.Get(), queue.Get(), r.code, ps);
        assert(s.left == (int)(16 * scale));
        assert(s.motion[0] == (-1 + .5f * scale) * 2 && s.motion[1] == -2.f && s.motion[2] == (.25f + .25f * scale) * 2);
    }
    puts("Outline widths passed.");
}
