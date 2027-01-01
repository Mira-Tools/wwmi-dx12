// Characters near the camera (fade_dxil.h): shaders written after what is known of the game's, compiled as they are, drawn
// on WARP before and after the change. Those of Direct3D 11 come from the same source: the engine's shader_edits.cpp has
// the same cases. Stands on its own: dxil_text.cpp, rfx_dxil.cpp and fade_dxil.cpp, and the DXC beside them.
#include "../../reshade_addon/rabbitfx/fade_dxil.h"
#include "../../reshade_addon/rabbitfx/rfx_dxil.h"
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {
int failures = 0;
void Check(bool ok, const std::string& what)
{
    if (ok) return;
    printf("FAILED %s\n", what.c_str());
    ++failures;
}
#define REQUIRE(x) \
    do { \
        if (!(x)) { \
            printf("near_fade.cpp:%d: %s\n", __LINE__, #x); \
            exit(1); \
        } \
    } while (0)

// m[3].x chooses between the lesser of two constants and an opacity that knows the camera. What is left out against a
// pattern depends on m[6].x, and on a mask in the vertices.
std::string Source(const std::string& camera, const std::string& share, const std::string& how = "[branch]")
{
    return R"(
cbuffer View : register(b0) { float4 v[300]; }
cbuffer Object : register(b2) { float4 p[20]; }
cbuffer Material : register(b4) { float4 m[20]; }
struct In { float4 color : COLOR0; float2 uv : TEXCOORD0; float4 position : SV_Position; };
float share(float x) { return )" + share + R"(; }
float4 main(In i) : SV_Target0
{
    float extra = 1, opacity;
    )" + how + R"( if (m[3].x >= 0.5) {
        )" + camera + R"(
    } else
        opacity = min(m[5].x, m[5].y);
    float noise = frac(frac(dot(floor(i.position.xy) + v[150].x, float2(0.06711056, 0.00583715))) * 52.9829189);
    float dissolved = m[6].x > 0.5 ? opacity - noise : 1;
    clip(min(dissolved, i.color.w - 0.3333));
    return float4(i.color.rgb * extra, 1);
}
)";
}
const char kVs[] = R"(
struct V { float4 color : COLOR0; float2 uv : TEXCOORD0; float4 p : SV_Position; };
V main(uint i : SV_VertexID)
{
    float2 at = float2(i == 1 ? 3 : -1, i == 2 ? -3 : 1);
    float w = i == 0 ? 20 : i == 1 ? 900 : 300;
    V o;
    o.color = float4(0.3, 0.6, 0.9, i == 2 ? 0 : 1);
    o.uv = at;
    o.p = float4(at, 0.5, 1) * w;
    return o;
}
)";

std::vector<uint8_t> Compile(const std::string& text, const wchar_t* target)
{
    DxcCreateInstanceProc create = nullptr;
    std::string why;
    REQUIRE(DxilText::Factory(create, why));
    ComPtr<IDxcLibrary> lib;
    ComPtr<IDxcCompiler> dxc;
    ComPtr<IDxcBlobEncoding> in, errors;
    ComPtr<IDxcOperationResult> r;
    ComPtr<IDxcBlob> out;
    HRESULT hr = E_FAIL;
    REQUIRE(SUCCEEDED(create(CLSID_DxcLibrary, IID_PPV_ARGS(&lib))) && SUCCEEDED(create(CLSID_DxcCompiler, IID_PPV_ARGS(&dxc))));
    REQUIRE(SUCCEEDED(lib->CreateBlobWithEncodingFromPinned(text.data(), (UINT32)text.size(), CP_UTF8, &in)));
    REQUIRE(SUCCEEDED(dxc->Compile(in.Get(), L"test", L"main", target, nullptr, 0, nullptr, 0, nullptr, &r)));
    if (FAILED(r->GetStatus(&hr)) || FAILED(hr)) {
        r->GetErrorBuffer(&errors);
        printf("%s\n", (const char*)errors->GetBufferPointer());
        exit(1);
    }
    REQUIRE(SUCCEEDED(r->GetResult(&out)));
    const auto* const p = static_cast<const uint8_t*>(out->GetBufferPointer());
    return { p, p + out->GetBufferSize() };
}

struct Ask {
    float chooses, way, near_end, far_end, first, second;
};
constexpr UINT kSide = 48;

struct Card {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> cl;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12DescriptorHeap> rtvs;
    ComPtr<ID3D12Resource> target, constants, readback;
    ComPtr<ID3D12Fence> fence;
    uint8_t* mapped = nullptr;
    uint64_t value = 0;
    std::vector<uint8_t> vs;
    static constexpr UINT kPitch = 1024;

    Card()
    {
        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<ID3DBlob> blob;
        const D3D12_COMMAND_QUEUE_DESC qd{};
        REQUIRE(SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) && SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))));
        REQUIRE(SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))));
        REQUIRE(SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))));
        REQUIRE(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))));
        REQUIRE(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&cl))));
        cl->Close();
        REQUIRE(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));
        D3D12_ROOT_PARAMETER rp[3]{};
        for (UINT i = 0; i < 3; ++i) {
            rp[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            rp[i].Descriptor.ShaderRegister = i * 2;
        }
        const D3D12_ROOT_SIGNATURE_DESC rsd{ 3, rp };
        REQUIRE(SUCCEEDED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)));
        REQUIRE(SUCCEEDED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root))));
        const auto resource = [&](D3D12_HEAP_TYPE type, const D3D12_RESOURCE_DESC& rd, D3D12_RESOURCE_STATES state) {
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = type;
            ComPtr<ID3D12Resource> r;
            REQUIRE(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&r))));
            return r;
        };
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = 3 * 8192;
        rd.Height = rd.DepthOrArraySize = rd.MipLevels = rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        constants = resource(D3D12_HEAP_TYPE_UPLOAD, rd, D3D12_RESOURCE_STATE_GENERIC_READ);
        REQUIRE(SUCCEEDED(constants->Map(0, nullptr, (void**)&mapped)));
        rd.Width = kPitch * kSide;
        readback = resource(D3D12_HEAP_TYPE_READBACK, rd, D3D12_RESOURCE_STATE_COPY_DEST);
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = rd.Height = kSide;
        rd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        target = resource(D3D12_HEAP_TYPE_DEFAULT, rd, D3D12_RESOURCE_STATE_RENDER_TARGET);
        const D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1 };
        REQUIRE(SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvs))));
        device->CreateRenderTargetView(target.Get(), nullptr, rtvs->GetCPUDescriptorHandleForHeapStart());
        vs = Compile(kVs, L"vs_6_0");
    }
    ComPtr<ID3D12PipelineState> Pipeline(const std::vector<uint8_t>& ps)
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = root.Get();
        pd.VS = { vs.data(), vs.size() };
        pd.PS = { ps.data(), ps.size() };
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1;
        pd.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
        pd.SampleDesc.Count = 1;
        pd.SampleMask = ~0u;
        pd.RasterizerState = { D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE };
        pd.BlendState.RenderTarget[0].RenderTargetWriteMask = 15;
        ComPtr<ID3D12PipelineState> pso;
        REQUIRE(SUCCEEDED(device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso))));
        return pso;
    }
    std::vector<float> Draw(ID3D12PipelineState* pso, const Ask& ask)
    {
        float* const view = (float*)mapped;
        float* const object = (float*)(mapped + 8192);
        float* const material = (float*)(mapped + 16384);
        memset(mapped, 0, 3 * 8192);
        for (int k = 0; k < 4; ++k) view[(44 + k) * 4 + k] = 1;
        view[150 * 4] = 3;
        object[20] = ask.way;
        const float scale = 1 / (ask.far_end - ask.near_end);
        material[12] = ask.chooses;
        const float places[] = { ask.near_end, scale, 0.25f, 2 };
        memcpy(material + 16, places, sizeof places);
        material[20] = ask.first, material[21] = ask.second, material[22] = 1;
        material[24] = material[28] = 1;
        material[32] = ask.near_end, material[33] = ask.far_end, material[34] = scale;
        REQUIRE(SUCCEEDED(allocator->Reset()) && SUCCEEDED(cl->Reset(allocator.Get(), pso)));
        const float black[4] = {};
        const D3D12_VIEWPORT vp{ 0, 0, kSide, kSide, 0, 1 };
        const D3D12_RECT sc{ 0, 0, kSide, kSide };
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
        cl->ClearRenderTargetView(rtv, black, 0, nullptr);
        cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        cl->RSSetViewports(1, &vp);
        cl->RSSetScissorRects(1, &sc);
        cl->SetGraphicsRootSignature(root.Get());
        for (UINT i = 0; i < 3; ++i) cl->SetGraphicsRootConstantBufferView(i, constants->GetGPUVirtualAddress() + i * 8192);
        cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cl->DrawInstanced(3, 1, 0, 0);
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = { target.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
        cl->ResourceBarrier(1, &b);
        const D3D12_TEXTURE_COPY_LOCATION src{ target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {} };
        D3D12_TEXTURE_COPY_LOCATION dst{ readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {} };
        dst.PlacedFootprint.Footprint = { DXGI_FORMAT_R32G32B32A32_FLOAT, kSide, kSide, 1, kPitch };
        cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        cl->ResourceBarrier(1, &b);
        REQUIRE(SUCCEEDED(cl->Close()));
        ID3D12CommandList* lists[] = { cl.Get() };
        queue->ExecuteCommandLists(1, lists);
        REQUIRE(SUCCEEDED(queue->Signal(fence.Get(), ++value)) && SUCCEEDED(fence->SetEventOnCompletion(value, nullptr)));
        REQUIRE(SUCCEEDED(device->GetDeviceRemovedReason()));
        const uint8_t* px = nullptr;
        REQUIRE(SUCCEEDED(readback->Map(0, nullptr, (void**)&px)));
        std::vector<float> out;
        for (UINT y = 0; y < kSide; ++y) {
            const float* const row = (const float*)(px + y * kPitch);
            out.insert(out.end(), row, row + kSide * 4);
        }
        readback->Unmap(0, nullptr);
        return out;
    }
};

size_t Left(const std::vector<float>& picture)
{
    size_t n = 0;
    for (size_t i = 3; i < picture.size(); i += 4) n += picture[i] != 0;
    return n;
}
RfxDxilResult Patch(const std::vector<uint8_t>& ps, bool decensor, bool no_fade, bool* ok)
{
    RfxDxilSpec spec;
    spec.decensor = decensor;
    spec.no_fade = no_fade;
    spec.inject = false;
    RfxDxilResult r;
    *ok = RfxDxilPatch(ps.data(), ps.size(), spec, r);
    return r;
}
} // namespace

int main()
{
    std::string why;
    REQUIRE(RfxDxilInit(std::filesystem::absolute("third_party/dxc/bin/x64").c_str(), why));
    Card card;
    const std::string share = "saturate(x)", depth = "share((i.position.w - m[4].x) * m[4].y)",
                      world = "float3 w = mul(float4(i.position.xyz, 1), float4x4(v[44], v[45], v[46], v[47])).xyz / i.position.w; ",
                      object = "float d = length(p[5].xyz - v[67].xyz); ";
    struct Case {
        const char* name;
        std::string camera, share;
    };
    const Case known[] = {
        { "the depth of the pixel", "opacity = " + depth + ";", share },
        { "the depth, and a constant on top", "opacity = min(" + depth + ", m[5].y);", share },
        { "the way to the pixel, smoothed", world + "float t = share((length(w) - m[8].x) / (m[8].y - m[8].x)); opacity = t * t * (3 - 2 * t) * m[5].z;", share },
        { "the way to the character, from the other end", object + "opacity = 1 - share((m[8].y - d) * m[8].z);", share },
        { "the way to the character, bent", object + "opacity = pow(share(d / m[4].x), m[4].w) * m[5].y;", "clamp(x, 0, 1)" },
        { "from a least opacity on", "opacity = lerp(m[4].z, 1, " + depth + ");", share },
        { "only for some", "float e = 1; [branch] if (m[7].x > 0) e = " + depth + "; opacity = min(e, m[5].y);", share },
    };
    const Ask asks[] = {
        { 1, 120, 100, 400, 1, 1 }, { 1, 20, 100, 400, 1, 1 }, // the camera is near, and next to it
        { 1, 120, 100, 400, 1, 0.5f }, { 1, 120, 100, 400, 0.3f, 1 }, // and the character is hidden by a skill
        { 0, 120, 100, 400, 1, 0.5f }, { 0, 120, 100, 400, 0.3f, 1 }, { 0, 120, 100, 400, 1, 1 }, // the other side
    };
    int cleared = 0;
    for (const char* how : { "[branch]", "[flatten]" })
        for (const Case& c : known) {
            if (how[1] == 'f' && c.camera.find("[branch]") != c.camera.npos) continue;
            const std::string name = std::string(how) + " " + c.name;
            const auto ps = Compile(Source(c.camera, c.share, how), L"ps_6_0");
            // The same one in which that share is what it is far away
            const auto far_away = Compile(Source(c.camera, c.camera.find("1 - share") != c.camera.npos ? "0" : "1", how), L"ps_6_0");
            bool ok = false, both_ok = false;
            const RfxDxilResult r = Patch(ps, false, true, &ok), both = Patch(ps, true, true, &both_ok);
            Check(ok && r.fade == (uint8_t)NearFadeDxil::kCleared && !r.unveiled, name + " is found: " + r.why);
            Check(both_ok && both.fade == (uint8_t)NearFadeDxil::kCleared, name + " is found with the decensor: " + both.why);
            // Together with the lights of RabbitFX, whose textures the bindings here have no place for.
            RfxDxilSpec lit;
            lit.decensor = false;
            lit.no_fade = true;
            RfxDxilResult glowing;
            Check(RfxDxilPatch(ps.data(), ps.size(), lit, glowing) && glowing.fade == (uint8_t)NearFadeDxil::kCleared,
                name + " is found while RabbitFX is put in: " + glowing.why);
            if (!ok || !both_ok) continue;
            ++cleared;
            const auto was = card.Pipeline(ps), is = card.Pipeline(r.code), wanted = card.Pipeline(far_away), two = card.Pipeline(both.code);
            size_t came_back = 0;
            for (const Ask& ask : asks) {
                const auto before = card.Draw(was.Get(), ask), after = card.Draw(is.Get(), ask);
                Check(after == card.Draw(wanted.Get(), ask), name + " draws like one without it");
                if (!ask.chooses) Check(after == before, name + " leaves the other side alone");
                // The decensor on top hides less, whatever it finds besides.
                const auto together = card.Draw(two.Get(), ask);
                Check(Left(together) >= Left(after), name + " hides no more with the decensor");
                if (!ask.chooses && ask.first < ask.second && both.unveiled)
                    Check(Left(together) > Left(after), name + " has the decensor's work as well");
                came_back += Left(after) - Left(before);
            }
            Check(came_back > kSide * kSide / 4, name + " hid something before: " + std::to_string(came_back));
        }

    const std::pair<const char*, std::string> unsure[] = {
        { "a constant alone", "opacity = m[5].z;" },
        { "a distance without a share", "opacity = (i.position.w - m[4].x) * m[4].y;" },
        { "the pattern in the same place", "opacity = " + depth + " - frac(i.position.x * 0.37) * 0.5;" },
        { "another use of the distance", "float t = " + depth + "; opacity = t; extra = t;" },
        { "more than a distance can hide", "opacity = " + depth + " * 0.5;" },
    };
    for (const auto& [name, camera] : unsure) {
        bool ok = false;
        const RfxDxilResult r = Patch(Compile(Source(camera, share), L"ps_6_0"), false, true, &ok);
        Check(!ok && r.code.empty() && r.fade == (uint8_t)NearFadeDxil::kLeft, std::string("left alone: ") + name + ": " + r.why);
    }
    std::string other_half = Source("opacity = " + depth + ";", share), other_side = other_half;
    other_half.replace(other_half.find(">= 0.5"), 6, ">= 0.7");
    other_side.replace(other_side.find("min(m[5].x, m[5].y)"), 19, "min(m[5].x, i.uv.x)");
    for (const std::string& source : { other_half, other_side, std::string("float4 main(float4 c : COLOR0) : SV_Target0 { clip(c.w - 0.5); return c; }") }) {
        bool ok = false;
        const RfxDxilResult r = Patch(Compile(source, L"ps_6_0"), false, true, &ok);
        Check(!ok && r.code.empty() && r.fade == (uint8_t)NearFadeDxil::kNone, "a shader without the choice stays as it is: " + r.why);
    }
    printf(failures ? "%d failures\n" : "Near fade passed: %d shaders draw without it, others are as they were.\n", failures ? failures : cleared);
    return failures ? 1 : 0;
}
