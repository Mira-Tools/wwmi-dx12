// Verify the actual patched DXIL on the software D3D12 device. Two rows share a root signature:
// original and patched, with a range of blue deltas and controls that change only red or green.
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <vector>

using Microsoft::WRL::ComPtr;
using Pixel = std::array<float, 4>;
using Bytes = std::vector<unsigned char>;

void RenderStars(const Bytes& vs, const Bytes& original, const Bytes& ps)
{
    constexpr unsigned width = 8;
    constexpr auto fmt = DXGI_FORMAT_R32G32B32A32_FLOAT;
    Pixel texels[4][width]{};
    const float blue[] = {0.f, .02f, .04f, .08f, .12f, .2f, 0.f, .18f};
    for (unsigned i = 0; i < width; ++i) {
        texels[0][i] = {.25f, .5f, .75f, 1.f};
        texels[1][i] = {.8f, 0.f, 0.f, 1.f};
        texels[2][i] = {.25f, .25f, .25f, 1.f};
        texels[3][i] = {.25f + (i == 7 ? .2f : 0.f), .25f + (i == 6 ? .2f : 0.f), .25f + blue[i], 1.f};
    }
    ComPtr<ID3D12Debug> debug;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) debug->EnableDebugLayer();
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<ID3D12Device> dev;
    assert(SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))));
    assert(SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))));
    assert(SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev))));
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> cl;
    D3D12_COMMAND_QUEUE_DESC qd{};
    assert(SUCCEEDED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))));
    assert(SUCCEEDED(dev->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&allocator))));
    assert(SUCCEEDED(dev->CreateCommandList(0, qd.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&cl))));

    D3D12_DESCRIPTOR_RANGE range{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 0 };
    D3D12_ROOT_PARAMETER roots[2]{};
    roots[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    roots[0].DescriptorTable = {1, &range};
    roots[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    roots[1].Constants = {0, 0, 4};
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    sampler.ShaderRegister = 1;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    D3D12_ROOT_SIGNATURE_DESC rs{2, roots, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> blob;
    ComPtr<ID3D12RootSignature> sig;
    assert(SUCCEEDED(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)));
    assert(SUCCEEDED(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&sig))));
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pipeline{};
    pipeline.pRootSignature = sig.Get();
    pipeline.VS = {vs.data(), vs.size()};
    pipeline.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pipeline.SampleMask = UINT_MAX;
    pipeline.SampleDesc.Count = 1;
    pipeline.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pipeline.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pipeline.RasterizerState.DepthClipEnable = TRUE;
    pipeline.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    pipeline.BlendState.RenderTarget[0] = {FALSE, FALSE, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD,
        D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, D3D12_LOGIC_OP_NOOP, D3D12_COLOR_WRITE_ENABLE_ALL};
    pipeline.NumRenderTargets = 1;
    pipeline.RTVFormats[0] = fmt;
    ComPtr<ID3D12PipelineState> states[2];
    for (unsigned i = 0; i < 2; ++i) {
        const auto& code = i ? ps : original;
        pipeline.PS = {code.data(), code.size()};
        const HRESULT hr = dev->CreateGraphicsPipelineState(&pipeline, IID_PPV_ARGS(&states[i]));
        if (FAILED(hr)) {
            D3D12_FEATURE_DATA_SHADER_MODEL sm{ D3D_SHADER_MODEL_6_0 };
            dev->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof sm);
            fprintf(stderr, "PSO %u: %08lx, SM%x, signatures VS %02x%02x PS %02x%02x patched %02x%02x\n",
                i, hr, sm.HighestShaderModel, vs[4],vs[5],original[4],original[5],ps[4],ps[5]);
            ComPtr<ID3D12InfoQueue> info;
            if (SUCCEEDED(dev.As(&info))) {
                for (UINT64 id = 0; id < info->GetNumStoredMessages(); ++id) {
                    SIZE_T n = 0;
                    info->GetMessage(id, nullptr, &n);
                    Bytes storage(n);
                    auto* msg = (D3D12_MESSAGE*)storage.data();
                    if (SUCCEEDED(info->GetMessage(id, msg, &n))) fprintf(stderr, "%s\n", msg->pDescription);
                }
            }
            std::abort();
        }
    }
    auto resource = [&](D3D12_HEAP_TYPE heap, UINT64 bytes, D3D12_RESOURCE_STATES state, bool target = false) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = heap;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = bytes ? D3D12_RESOURCE_DIMENSION_BUFFER : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Layout = bytes ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR : D3D12_TEXTURE_LAYOUT_UNKNOWN;
        rd.Width = bytes ? bytes : width;
        rd.Height = target ? 2 : 1;
        rd.MipLevels = rd.DepthOrArraySize = rd.SampleDesc.Count = 1;
        rd.Format = bytes ? DXGI_FORMAT_UNKNOWN : fmt;
        if (target) rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        ComPtr<ID3D12Resource> r;
        assert(SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&r))));
        return r;
    };
    auto transition = [&](ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Transition = {r, 0, from, to};
        cl->ResourceBarrier(1, &barrier);
    };
    auto upload = resource(D3D12_HEAP_TYPE_UPLOAD, 2048, D3D12_RESOURCE_STATE_GENERIC_READ);
    auto output = resource(D3D12_HEAP_TYPE_DEFAULT, 0, D3D12_RESOURCE_STATE_RENDER_TARGET, true);
    auto read = resource(D3D12_HEAP_TYPE_READBACK, 512, D3D12_RESOURCE_STATE_COPY_DEST);
    ComPtr<ID3D12Resource> textures[4];
    ComPtr<ID3D12DescriptorHeap> rtHeap, srvs;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
    assert(SUCCEEDED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtHeap))));
    hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    assert(SUCCEEDED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srvs))));
    const auto rtv = rtHeap->GetCPUDescriptorHandleForHeapStart();
    dev->CreateRenderTargetView(output.Get(), nullptr, rtv);
    auto handle = srvs->GetCPUDescriptorHandleForHeapStart();
    void* data = nullptr;
    assert(SUCCEEDED(upload->Map(0, nullptr, &data)));
    for (unsigned i = 0; i < 4; ++i) {
        memcpy((char*)data + i * 512, texels[i], sizeof texels[i]);
        textures[i] = resource(D3D12_HEAP_TYPE_DEFAULT, 0, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        src.PlacedFootprint = {i * 512u, {fmt, width, 1, 1, 256}};
        D3D12_TEXTURE_COPY_LOCATION dst{textures[i].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        transition(textures[i].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        dev->CreateShaderResourceView(textures[i].Get(), nullptr, handle);
        handle.ptr += dev->GetDescriptorHandleIncrementSize(hd.Type);
    }
    upload->Unmap(0, nullptr);
    cl->SetGraphicsRootSignature(sig.Get());
    ID3D12DescriptorHeap* heaps[]{srvs.Get()};
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetGraphicsRootDescriptorTable(0, srvs->GetGPUDescriptorHandleForHeapStart());
    const float params[4]{0, 2, 0, 0};
    cl->SetGraphicsRoot32BitConstants(1, 4, params, 0);
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl->OMSetRenderTargets(1, &rtv, false, nullptr);
    const D3D12_RECT rect{0, 0, width, 2};
    cl->RSSetScissorRects(1, &rect);
    for (unsigned row = 0; row < 2; ++row) {
        D3D12_VIEWPORT vp{0, (float)row, (float)width, 1, 0, 1};
        cl->RSSetViewports(1, &vp);
        cl->SetPipelineState(states[row].Get());
        cl->DrawInstanced(3, 1, 0, 0);
    }
    transition(output.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION src{output.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION dst{read.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dst.PlacedFootprint = {0, {fmt, width, 2, 1, 256}};
    cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    assert(SUCCEEDED(cl->Close()));
    ID3D12CommandList* lists[]{cl.Get()};
    queue->ExecuteCommandLists(1, lists);
    ComPtr<ID3D12Fence> fence;
    assert(SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));
    assert(SUCCEEDED(queue->Signal(fence.Get(), 1)));
    assert(SUCCEEDED(fence->SetEventOnCompletion(1, nullptr)));
    assert(SUCCEEDED(read->Map(0, nullptr, &data)));
    const float weights[width]{0, 0, 0, .5f, 1, 1, 0, 0};
    float error = 0;
    for (unsigned row = 0; row < 2; ++row) {
        const auto* pixels = (const Pixel*)((const char*)data + row * 256);
        printf("WARP %s red:", row ? "patched" : "original");
        for (unsigned i = 0; i < width; ++i) {
            const float scalar = .8f * (row ? weights[i] : 1.f);
            printf(" %.4f", pixels[i][0]);
            for (unsigned c = 0; c < 4; ++c) {
                const float expected = c == 3 ? 1.f : texels[0][i][c] * scalar * scalar;
                assert(std::isfinite(pixels[i][c]));
                error = std::max(error, std::abs(pixels[i][c] - expected));
            }
        }
        puts("");
    }
    read->Unmap(0, nullptr);
    printf("Max RGBA error: %.9g\n", error);
    assert(error < 0.00001f);
}
