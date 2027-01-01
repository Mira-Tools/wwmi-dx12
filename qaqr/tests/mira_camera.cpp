// The View constants of a made-up game, filled and bound the way Unreal does on Direct3D 12, changed by the add-on
// before the card reads them. The constants and the arithmetic they come from are those of the engine's own tests.
#include "mira.h"
#include "../../reshade_addon/hooks/command_list_registry.h"
#include "../../reshade_addon/hooks/pipeline_registry.h"
#include "../../reshade_addon/mods/layout_registry.h"
#include "Mira/Camera.h"
#include "../../third_party/3Dmigoto/qaqr/tests/camera_unreal.h"
#include <chrono>
#include <numeric>

namespace {
namespace Camera = Mira::Camera;
constexpr uint64_t kLayout = 0x77;
constexpr uint32_t kViewBytes = 512 * 16;
constexpr uint64_t kBase = 0x10000, kShadow = 0x20000, kCompute = 0x30000;
constexpr uint32_t kPipelines = 200;

std::vector<char> Shader(const char* name)
{
    std::ifstream in(std::filesystem::path("build_addon/mira-test") / name, std::ios::binary);
    std::vector<char> out((std::istreambuf_iterator<char>(in)), {});
    REQUIRE(!out.empty());
    return out;
}

// Another module's camera: a metre back, half a metre up, turned a little.
struct Aside final : Camera::Source {
    bool on = false;
    bool Sample(const Camera::WorldPose& game, Camera::WorldPose& out) override
    {
        out = game;
        out.position = out.position + Camera::Vec3{ 0.3f, 0.5f, -1.f };
        return on;
    }
};

struct Game {
    Gpu& gpu;
    ComPtr<ID3D12Resource> ring, seen, root_blob;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> compute;
    uint8_t* memory = nullptr;
    uint64_t used = 0;
    unreal::Rng rng{ 42 };
    unreal::Camera now, before;
    std::vector<int> order, gaps;
    int frame = 0;
    command_list* const list = reinterpret_cast<command_list*>(&failures);
    static constexpr uint64_t kRing = 32ull << 20;

    unreal::Buffer view;
    unreal::Mat shadow;
    uint64_t first_view = 0, second_view = 0, shadow_cb = 0;

    explicit Game(Gpu& g)
        : gpu(g)
    {
        ring = gpu.Buffer(D3D12_HEAP_TYPE_UPLOAD, kRing, D3D12_RESOURCE_STATE_GENERIC_READ);
        REQUIRE(SUCCEEDED(ring->Map(0, nullptr, reinterpret_cast<void**>(&memory))));
        seen = gpu.Buffer(D3D12_HEAP_TYPE_DEFAULT, 65536, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        now.at[0] = 123456;
        now.at[1] = -7890;
        now.at[2] = 2345;
        now.nearPlane = 1;
        unreal::jitter(now, 0, true);
        before = now;
        order.resize(unreal::view(now, before, 0, rng).size());
        std::iota(order.begin(), order.end(), 0);
        gaps.assign(order.size(), 0);

        // Root constant buffers b0 to b3 and the output, as the game's root signatures have them.
        pipeline_layout_param params[5];
        D3D12_ROOT_PARAMETER rp[5]{};
        for (uint32_t i = 0; i < 5; ++i) {
            params[i] = pipeline_layout_param(descriptor_range{ 0, i < 4 ? i : 0, 0, 1, shader_stage::all, 1,
                i < 4 ? descriptor_type::constant_buffer : descriptor_type::unordered_access_view });
            rp[i].ParameterType = i < 4 ? D3D12_ROOT_PARAMETER_TYPE_CBV : D3D12_ROOT_PARAMETER_TYPE_UAV;
            rp[i].Descriptor.ShaderRegister = i < 4 ? i : 0;
        }
        g_layouts.Register(5, params, kLayout);
        const auto vs = Shader("vs.cso"), base = Shader("ps_base.cso"), shade = Shader("ps_shadow.cso"),
                   cs = Shader("cs.cso");
        const auto desc = [](const std::vector<char>& code) {
            shader_desc d{};
            d.code = code.data();
            d.code_size = code.size();
            return d;
        };
        shader_desc v = desc(vs), b = desc(base), s = desc(shade), c = desc(cs);
        const auto graphics = [&](uint64_t handle, shader_desc& ps) {
            const pipeline_subobject parts[] = { { pipeline_subobject_type::vertex_shader, 1, &v },
                { pipeline_subobject_type::pixel_shader, 1, &ps } };
            on_init_pipeline(nullptr, { kLayout }, 2, parts, { handle });
        };
        for (uint32_t i = 0; i < kPipelines; ++i) graphics(kBase + i, b);
        graphics(kShadow, s);
        const pipeline_subobject parts[] = { { pipeline_subobject_type::compute_shader, 1, &c } };
        on_init_pipeline(nullptr, { kLayout }, 1, parts, { kCompute });

        D3D12_ROOT_SIGNATURE_DESC rsd{ 5, rp };
        ComPtr<ID3DBlob> blob, error;
        REQUIRE(SUCCEEDED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)));
        REQUIRE(SUCCEEDED(gpu.device->CreateRootSignature(
            0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root))));
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = root.Get();
        pd.CS = { cs.data(), cs.size() };
        REQUIRE(SUCCEEDED(gpu.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&compute))));
    }
    uint64_t Put(const void* data, size_t bytes)
    {
        used = (used + 255) & ~255ull;
        if (used + bytes > kRing) used = 0;
        memcpy(memory + used, data, bytes);
        const uint64_t va = ring->GetGPUVirtualAddress() + used;
        used += bytes;
        return va;
    }
    void Bind(CmdRootArgs& args, uint32_t param, uint64_t va) const
    {
        RootCbvBind& b = g_command_lists.Cbv(list).binds[param];
        b.res = ring.Get();
        b.va = va;
        args.kind[param] = CmdRootArgs::kCbv;
        args.value[param] = va;
    }
    void Fill()
    {
        before = now;
        ++frame;
        now.yaw += unreal::uniform(rng, -1, 1);
        now.pitch = std::clamp(now.pitch + unreal::uniform(rng, -1, 1), -60., 30.);
        for (auto& x : now.at) x += float(unreal::uniform(rng, -4, 4));
        unreal::jitter(now, frame, true);
        view = unreal::lay_out(unreal::view(now, before, frame, rng), order, gaps, 512, rng);
        first_view = Put(view.data(), kViewBytes);
        second_view = Put(view.data(), kViewBytes); // for passes with settings of their own
        // From the screen to a shadow map, as the processor works it out.
        unreal::Camera sun;
        sun.yaw = 40;
        sun.pitch = -55;
        const unreal::Mat screen{ { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 0, 1 }, { 0, 0, now.nearPlane, 0 } } };
        const unreal::Mat box{ { { 4e-4f, 0, 0, 0 }, { 0, -4e-4f, 0, 0 }, { 0, 0, 2e-5f, 0 }, { .5f, .5f, .5f, 1 } } };
        shadow = screen * unreal::Products(now).ctw *
            unreal::move(now.at[0] - 123400, now.at[1] + 7800, now.at[2] - 2300) * sun.view() * box;
        std::array<unreal::Mat, 4> constants{ shadow };
        for (int i = 1; i < 4; ++i)
            for (auto& row : constants[i].v)
                for (float& x : row) x = float(i * 3 + 1);
        shadow_cb = Put(&constants, sizeof constants);
    }
    // The game's recording thread: a depth pass, a base pass and a few shadows, then the card.
    double Record(uint32_t draws)
    {
        g_command_lists.Gfx(list) = {};
        CmdRootArgs& args = g_command_lists.GfxRoot(list);
        args = {};
        args.layout = kLayout;
        std::vector<uint64_t> objects(draws), materials(kPipelines);
        float fill[45][4]{};
        for (uint64_t& va : objects) va = Put(fill, 720);
        for (uint64_t& va : materials) va = Put(fill, 640);
        const auto t0 = std::chrono::steady_clock::now();
        for (uint32_t i = 0; i < draws; ++i) {
            const uint32_t p = i * 7 % kPipelines;
            g_command_lists.Gfx(list).gfx_pso = kBase + p;
            Bind(args, 0, objects[i]);
            Bind(args, 1, i < draws / 2 ? first_view : second_view);
            Bind(args, 3, materials[p]);
            MiraDx12::BeforeDrawIndexed(list, 300, i, 0);
        }
        g_command_lists.Gfx(list).gfx_pso = kShadow;
        Bind(args, 2, shadow_cb);
        MiraDx12::BeforeDraw(list);
        const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();

        CmdRootArgs& cs = *g_command_lists.CmpRoot(list);
        cs = {};
        cs.layout = kLayout;
        g_command_lists.Gfx(list).cmp_pso = kCompute;
        Bind(cs, 1, second_view);
        Bind(cs, 2, shadow_cb);
        MiraDx12::BeforeDispatch(list);
        return us;
    }
    std::vector<float> Seen()
    {
        gpu.Begin();
        gpu.list->SetComputeRootSignature(root.Get());
        gpu.list->SetPipelineState(compute.Get());
        for (uint32_t i = 0; i < 4; ++i)
            gpu.list->SetComputeRootConstantBufferView(i, i == 2 ? shadow_cb : second_view);
        gpu.list->SetComputeRootUnorderedAccessView(4, seen->GetGPUVirtualAddress());
        gpu.list->Dispatch(9, 1, 1);
        gpu.Submit();
        const auto bytes = gpu.Bytes(seen.Get(), 528 * 16, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        std::vector<float> out(528 * 4);
        memcpy(out.data(), bytes.data(), bytes.size());
        return out;
    }
    const float* At(uint64_t va) const
    {
        return reinterpret_cast<const float*>(memory + (va - ring->GetGPUVirtualAddress()));
    }
};
} // namespace

void TestCamera(bool hardware)
{
    Gpu gpu(hardware);
    Scripts(gpu, "camera",
        { { "d3dx.ini", "[System]\ncheck_foreground_window = 0\nconfig_initialization_delay = 0\n" },
            { "mira-camera.ini", "[camera]\nenabled=on\n" } });
    Game game(gpu);
    Aside aside;
    const uint32_t draws = 2000;

    // Without a camera to show, the game's constants stay as they are and nothing is read.
    for (int i = 0; i < 4; ++i) {
        game.Fill();
        game.Record(draws);
        Frame(gpu);
    }
    CHECK(!(MiraDx12::g_watch.load() & MiraDx12::kWatchCamera) && !MiraDx12::TakeCameraCost().looks);

    Camera::SetSource(&aside);
    int learnt = -1;
    for (int i = 0; i < 400 && learnt < 0; ++i) {
        Frame(gpu);
        game.Fill();
        game.Record(200);
        CHECK(!memcmp(game.At(game.first_view), game.view.data(), kViewBytes));
        if (Camera::GetStatus().ready) learnt = i;
    }
    printf("  View constants understood after %d frames\n", learnt);
    REQUIRE(learnt >= 0);

    aside.on = true;
    MiraDx12::TakeCameraCost();
    double error = 0;
    std::vector<double> times;
    int shown = 0, settled = 0;
    constexpr int kFrames = 120;
    double us = 0;
    MiraDx12::CameraCost last{}, total{};
    for (int i = 0; i < kFrames; ++i) {
        Frame(gpu);
        game.Fill();
        const double took = game.Record(draws);
        last = MiraDx12::TakeCameraCost();
        const float* const first = game.At(game.first_view);
        CHECK(!memcmp(first, game.At(game.second_view), kViewBytes)); // every copy of it, alike
        const int origin = game.view.row_of(Camera::Field::WorldCameraOrigin);
        const float* const at = first + origin * 4;
        double away = 0;
        for (int k = 0; k < 3; ++k) away += std::pow(at[k] - game.now.at[k], 2);
        away = std::sqrt(away) / 100;
        if (i && std::abs(away - std::sqrt(0.3 * 0.3 + 0.5 * 0.5 + 1)) < 0.01) ++shown;
        if (i >= kFrames / 2) {
            ++settled;
            times.push_back(took);
            total.looks += last.looks;
            total.bytes += last.bytes;
            total.us += last.us;
        }
        if (i < 20) continue;
        // The shadow as the game would have worked it out for the camera that is shown.
        unreal::Mat ctw;
        memcpy(&ctw, first + game.view.row_of(Camera::Field::ClipToTranslatedWorld) * 4, sizeof ctw);
        unreal::Camera sun;
        sun.yaw = 40;
        sun.pitch = -55;
        const unreal::Mat screen{ { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 0, 1 }, { 0, 0, 1, 0 } } };
        const unreal::Mat box{ { { 4e-4f, 0, 0, 0 }, { 0, -4e-4f, 0, 0 }, { 0, 0, 2e-5f, 0 }, { .5f, .5f, .5f, 1 } } };
        const unreal::Mat want =
            screen * ctw * unreal::move(at[0] - 123400, at[1] + 7800, at[2] - 2300) * sun.view() * box;
        const float* const got = game.At(game.shadow_cb);
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 3; ++c)
                error = (std::max)(error,
                    std::abs(double(got[r * 4 + c]) - want.v[r][c]) / (std::max)(1., std::abs(double(want.v[r][c]))));
        CHECK(got[16] == 4.f && got[60] == 10.f); // the constants beside it
        if (i % 20) continue;
        const std::vector<float> seen = game.Seen(); // and the card reads what was written
        CHECK(!memcmp(seen.data(), first, kViewBytes) && !memcmp(seen.data() + 2048, got, 256));
    }
    printf("  shown from elsewhere in %d of %d frames, shadows within %.1e\n", shown, kFrames - 1, error);
    CHECK(shown == kFrames - 1 && error < 1e-3);
    std::ranges::sort(times);
    printf("  %s: %.0f us for the %u draws of a frame (median of %d); %.1f buffers and %.1f KB read in %.0f us of it\n",
        hardware ? "graphics card" : "software adapter", times[times.size() / 2], draws, settled,
        (double)total.looks / settled, (double)total.bytes / 1024 / settled, total.us / settled);
    CHECK(total.looks / settled < 12);

    // A pipeline whose handle is used again for shaders that declare something else.
    on_destroy_pipeline(nullptr, { kShadow });
    Camera::SetSource(nullptr);
    for (int i = 0; i < 4; ++i) {
        Frame(gpu);
        game.Fill();
        us = game.Record(draws);
    }
    CHECK(!memcmp(game.At(game.first_view), game.view.data(), kViewBytes));
    printf("  %.0f us for the same draws without another camera\n", us);
    MiraDx12::ForgetResource(game.ring.Get());
}
