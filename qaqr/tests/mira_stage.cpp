// A bone table bound in place of the game's: the card, and the add-on's own record of the list, have to see the same.
#include "mira.h"
#include "../../reshade_addon/hooks/command_list_registry.h"
#include "../../reshade_addon/mods/game_cb_reader.h"
#include "../../reshade_addon/mods/layout_registry.h"

namespace {
constexpr uint64_t kLayout = 0x99;
constexpr uint32_t kPrev = 1, kNow = 2; // the root parameters of vs-cb3 and vs-cb4

std::vector<char> Shader(const char* name)
{
    std::ifstream in(std::filesystem::path("build_addon/mira-test") / name, std::ios::binary);
    std::vector<char> out((std::istreambuf_iterator<char>(in)), {});
    REQUIRE(!out.empty());
    return out;
}
} // namespace

void TestStage()
{
    Gpu gpu;
    FakeApi api(gpu.list.Get());
    command_list* const list = api.List();

    // Object, previous and present table, as the game's root signatures have them.
    const uint32_t registers[] = { 2, 3, 4 };
    pipeline_layout_param params[3];
    D3D12_ROOT_PARAMETER rp[3]{};
    for (uint32_t i = 0; i < 3; ++i) {
        params[i] = pipeline_layout_param(
            descriptor_range{ 0, registers[i], 0, 1, shader_stage::vertex, 1, descriptor_type::constant_buffer });
        rp[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        rp[i].Descriptor.ShaderRegister = registers[i];
    }
    g_layouts.Register(3, params, kLayout);
    int now = -1, prev = -1;
    g_layouts.BoneRoots(kLayout, &now, &prev);
    REQUIRE(now == (int)kNow && prev == (int)kPrev);
    const D3D12_ROOT_SIGNATURE_DESC rsd{ 3, rp };
    ComPtr<ID3DBlob> blob, error;
    ComPtr<ID3D12RootSignature> root;
    REQUIRE(SUCCEEDED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)));
    REQUIRE(SUCCEEDED(
        gpu.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root))));
    const auto vs = Shader("vs_bones.cso"), ps = Shader("ps_bones.cso");
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root.Get();
    pd.VS = { vs.data(), vs.size() };
    pd.PS = { ps.data(), ps.size() };
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = ~0u;
    pd.RasterizerState = { D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE };
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
    pd.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> pso;
    REQUIRE(SUCCEEDED(gpu.device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso))));

    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = 4; // a pixel for each draw
    rd.Height = rd.DepthOrArraySize = rd.MipLevels = rd.SampleDesc.Count = 1;
    rd.Format = pd.RTVFormats[0];
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ComPtr<ID3D12Resource> target;
    REQUIRE(SUCCEEDED(gpu.device->CreateCommittedResource(
        &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target))));
    const D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1 };
    ComPtr<ID3D12DescriptorHeap> rtvs;
    REQUIRE(SUCCEEDED(gpu.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvs))));
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
    gpu.device->CreateRenderTargetView(target.Get(), nullptr, rtv);

    // Two tables of the game in one upload heap, and two of ours in another.
    const auto tables = [&](float first) {
        auto buffer = gpu.Buffer(D3D12_HEAP_TYPE_UPLOAD, 2 * kBoneCBBytes, D3D12_RESOURCE_STATE_GENERIC_READ);
        float* rows = nullptr;
        REQUIRE(SUCCEEDED(buffer->Map(0, nullptr, reinterpret_cast<void**>(&rows))));
        for (uint32_t i = 0; i < 2 * kBoneCBBytes / 4; ++i) rows[i] = first + (i >= kBoneCBBytes / 4 ? 1.f : 0.f);
        buffer->Unmap(0, nullptr);
        return buffer;
    };
    const auto game = tables(10), ours = tables(20);
    const auto bind = [](const ComPtr<ID3D12Resource>& of, uint32_t table) {
        const uint64_t offset = table * kBoneCBBytes;
        return RootCbvBind{ of.Get(), of->GetGPUVirtualAddress() + offset, offset, RootCbvBind::kToEnd };
    };
    const auto read = [&](uint32_t param) { // as merged skeletons and scripts do
        float row[4]{};
        CHECK(g_game_cbs.ReadRootCbv(list, param, row, sizeof row));
        return row[0];
    };

    gpu.Begin();
    gpu.list->SetPipelineState(pso.Get());
    gpu.list->SetGraphicsRootSignature(root.Get());
    gpu.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
    gpu.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    CmdRootArgs& args = g_command_lists.GfxRoot(list);
    args = {};
    args.layout = kLayout;
    uint32_t drawn = 0;
    const auto draw = [&](float wants_prev, float wants_now) {
        CHECK(read(kPrev) == wants_prev && read(kNow) == wants_now);
        CHECK(args.kind[kNow] == CmdRootArgs::kCbv && args.value[kNow] == g_command_lists.Cbv(list).binds[kNow].va);
        const D3D12_VIEWPORT vp{ (float)drawn, 0, 1, 1, 0, 1 };
        const D3D12_RECT scissor{ (LONG)drawn, 0, (LONG)drawn + 1, 1 };
        gpu.list->RSSetViewports(1, &vp);
        gpu.list->RSSetScissorRects(1, &scissor);
        gpu.list->DrawInstanced(1, 1, 0, 0);
        ++drawn;
    };
    MiraDx12::BindRootCbv(list, kPrev, bind(game, 0));
    MiraDx12::BindRootCbv(list, kNow, bind(game, 1));
    draw(10, 11);
    MiraDx12::BindRootCbv(list, kPrev, bind(ours, 0));
    MiraDx12::BindRootCbv(list, kNow, bind(ours, 1));
    draw(20, 21);
    MiraDx12::BindRootCbv(list, kNow, bind(game, 1)); // one of them back
    draw(20, 11);

    const auto back = gpu.Buffer(D3D12_HEAP_TYPE_READBACK, 256, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = { target.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
    gpu.list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION to{ back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
    to.PlacedFootprint.Footprint = { rd.Format, 4, 1, 1, 256 };
    const D3D12_TEXTURE_COPY_LOCATION from{ target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
    gpu.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    gpu.Submit();
    const float* seen = nullptr;
    REQUIRE(SUCCEEDED(back->Map(0, nullptr, reinterpret_cast<void**>(const_cast<float**>(&seen)))));
    const float wanted[3][2] = { { 10, 11 }, { 20, 21 }, { 20, 11 } };
    for (uint32_t i = 0; i < drawn; ++i)
        if (seen[i * 4] != wanted[i][0] || seen[i * 4 + 1] != wanted[i][1]) {
            printf("  draw %u: tables %g and %g, not %g and %g\n", i, seen[i * 4], seen[i * 4 + 1], wanted[i][0],
                wanted[i][1]);
            ++failures;
        }
    for (const auto& res : { game, ours }) g_game_cbs.Forget(res.Get());
    CHECK(!MiraDx12::StageStep()); // nothing asks for the calls of a stage
}
