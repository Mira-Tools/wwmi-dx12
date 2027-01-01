// A made-up game with characters that four threads record in five passes, as the stage (reshade_addon/mira/stage.cpp)
// makes them dance. What the card made of every vertex is read back.
#include "../../third_party/3Dmigoto/qaqr/tests/synthetic_character.h"
#include "../../third_party/3Dmigoto/qaqr/tests/synthetic_face.h"
#include "../../third_party/3Dmigoto/qaqr/tests/synthetic_motion.h"
#include "../../third_party/3Dmigoto/DirectX11/Mira/stage/director.h"
#include "../../third_party/3Dmigoto/DirectX11/Mira/stage/faces.h"
#include "mira_table.h"
#include "../../reshade_addon/hooks/cmd_bind_hooks.h"
#include "../../reshade_addon/hooks/command_list_registry.h"
#include "../../reshade_addon/hooks/pipeline_registry.h"
#include "../../reshade_addon/hooks/resource_tracker.h"
#include "../../reshade_addon/mods/game_cb_reader.h"
#include "../../reshade_addon/mods/layout_registry.h"
#include "../../reshade_addon/shapekeys/shapekey_chain.h"
#include <barrier>
#include <random>
#include <thread>

namespace Mira {
mira::stage::Director* Stage();
mira::stage::Reply StageCommand(std::span<const std::string>);
void StageReload();
}

namespace {
using synthetic::Character;
using mira::rig::Affine;
using Vec3 = mira::math::Vec3;

constexpr uint64_t kLayout = 0xDA, kFaceLayout = 0xFA, kKeysLayout = 0xFB;
enum Root : uint32_t { kObject, kPrev, kNow, kWhere, kSeen };
constexpr uint32_t kPasses = 5, kThreads = 4;
constexpr uint32_t kImagePass = 4; // its shader has the table in vs-cb3, and other constants in vs-cb4

std::vector<char> Shader(const char* name)
{
    std::ifstream in(std::filesystem::path("build_addon/mira-test") / name, std::ios::binary);
    std::vector<char> out((std::istreambuf_iterator<char>(in)), {});
    REQUIRE(!out.empty());
    return out;
}

// The memory of a frame's constants, used again once the card is done with the frame.
struct Heap {
    static constexpr uint32_t kFrames = 5;
    ComPtr<ID3D12Resource> res;
    uint8_t* to = nullptr;
    uint64_t part, used = 0, start = 0;
    Heap(Gpu& gpu, uint64_t bytes)
        : part(bytes)
    {
        res = gpu.Buffer(D3D12_HEAP_TYPE_UPLOAD, bytes * kFrames, D3D12_RESOURCE_STATE_GENERIC_READ);
        REQUIRE(SUCCEEDED(res->Map(0, nullptr, reinterpret_cast<void**>(&to))));
    }
    void Begin(uint32_t frame)
    {
        start = frame % kFrames * part;
        used = 0;
    }
    uint64_t Push(const void* data, uint64_t bytes)
    {
        const uint64_t at = start + used;
        used += (bytes + 255) & ~255ull;
        REQUIRE(used <= part);
        memcpy(to + at, data, bytes);
        return at;
    }
};

struct Mesh {
    const Character& who;
    synthetic::Made face; // that shape keys move, behind the other vertices
    ComPtr<ID3D12Resource> pool, indices;
    uint64_t skin = 0;
    explicit Mesh(Gpu& gpu, const Character& of)
        : who(of)
    {
        const synthetic::Frame here{ of.joints[(size_t)of.find("Head")].at, of.right, of.front };
        face = synthetic::clear_face(&here);
        const auto& m = of.mesh;
        auto positions = m.positions;
        positions.insert(positions.end(), face.shape.positions.begin(), face.shape.positions.end());
        std::vector<uint8_t> all(positions.size() * 12);
        memcpy(all.data(), positions.data(), all.size());
        all.resize((all.size() + 255) & ~size_t(255));
        skin = all.size();
        for (size_t v = 0; v < m.positions.size(); ++v) {
            for (const auto b : m.bones[v]) all.push_back((uint8_t)b);
            all.insert(all.end(), m.weights[v].begin(), m.weights[v].end());
        }
        all.resize(all.size() + 4096, 0xCD); // another mesh of the pool follows
        pool = gpu.Filled(all.data(), all.size());
        indices = gpu.Filled(m.indices.data(), m.indices.size() * 4);
    }
    uint32_t Vertices() const { return (uint32_t)who.mesh.positions.size(); }
};

struct Actor {
    const Mesh* mesh;
    Vec3 at;
    float phase;
    uint32_t first = 0; // where its vertices are written down in a pass
    uint64_t object = 0;
    ID3D12Resource* keys = nullptr; // what the shader of the shape keys put out, read as vertices
    std::vector<uint64_t> now, prev; // offsets of its tables
    std::vector<std::vector<Affine>> game; // what is in them
};

struct Stage {
    Gpu& gpu;
    Heap heap;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso[2];
    std::vector<std::unique_ptr<Mesh>> meshes;
    std::vector<Actor> actors;
    uint32_t vertices = 0;
    ComPtr<ID3D12Resource> seen;
    struct Recorder {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        std::unique_ptr<FakeApi> api;
        uint64_t believed[3]{}; // what the game thinks is bound at b2, b3, b4: it does not bind that again
    };
    Recorder passes[kPasses];
    uint32_t frame = 0;
    bool copies = true; // last frame's tables are written again, else they stay where they are
    std::atomic<uint32_t> next{ 0 }, swapped{ 0 }, wrong{ 0 };
    std::barrier<> begin{ kThreads + 1 }, end{ kThreads + 1 };
    std::vector<std::thread> threads;

    Stage(Gpu& g, std::initializer_list<const Character*> kinds);
    void Record(uint32_t pass);
    void Step();
    std::vector<float> Seen(); // executes this frame's lists
    float* At(std::vector<float>& all, uint32_t pass, const Actor& a) const
    {
        return &all[((size_t)pass * vertices + a.first) * 6];
    }
};

// A root argument set by the game, as the hook writes it down.
void GameSet(Stage::Recorder& r, uint32_t param, ID3D12Resource* res, uint64_t offset)
{
    const uint64_t va = res->GetGPUVirtualAddress() + offset;
    if (r.believed[param] == va) return;
    r.believed[param] = va;
    const buffer_range range{ { reinterpret_cast<uint64_t>(res) }, offset, UINT64_MAX };
    r.list->SetGraphicsRootConstantBufferView(param, va);
    on_push_descriptors(r.api->List(), shader_stage::all_graphics, { kLayout }, param,
        { {}, 0, 0, 1, descriptor_type::constant_buffer, &range });
}

Stage::Stage(Gpu& g, std::initializer_list<const Character*> kinds)
    : gpu(g),
      heap(g, 8ull << 20)
{
    pipeline_layout_param params[5];
    D3D12_ROOT_PARAMETER rp[5]{};
    for (uint32_t i = 0; i < 3; ++i) {
        params[i] = pipeline_layout_param(
            descriptor_range{ 0, i + 2, 0, 1, shader_stage::vertex, 1, descriptor_type::constant_buffer });
        rp[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        rp[i].Descriptor.ShaderRegister = i + 2;
    }
    params[kWhere] = pipeline_layout_param(constant_range{ 0, 5, 0, 1, shader_stage::vertex });
    rp[kWhere].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[kWhere].Constants = { 5, 0, 1 };
    params[kSeen] = pipeline_layout_param(
        descriptor_range{ 0, 0, 0, 1, shader_stage::vertex, 1, descriptor_type::unordered_access_view });
    rp[kSeen].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    g_layouts.Register(5, params, kLayout);
    const D3D12_ROOT_SIGNATURE_DESC rsd{ 5, rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
    ComPtr<ID3DBlob> blob, error;
    REQUIRE(SUCCEEDED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)));
    REQUIRE(SUCCEEDED(
        gpu.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root))));
    struct Element {
        uint32_t index;
        DXGI_FORMAT format;
        uint32_t slot, offset, stride;
    };
    const Element list[] = { { 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, 12 }, { 3, DXGI_FORMAT_R8G8B8A8_UINT, 4, 0, 16 },
        { 14, DXGI_FORMAT_R8G8B8A8_UINT, 4, 4, 16 }, { 4, DXGI_FORMAT_R8G8B8A8_UNORM, 4, 8, 16 },
        { 15, DXGI_FORMAT_R8G8B8A8_UNORM, 4, 12, 16 } };
    std::vector<D3D12_INPUT_ELEMENT_DESC> native;
    std::vector<input_element> shown;
    for (const Element& e : list) {
        native.push_back({ "ATTRIBUTE", e.index, e.format, e.slot, e.offset });
        shown.push_back({ e.index, "ATTRIBUTE", e.index, (format)e.format, e.slot, e.offset, e.stride, 0 });
    }
    for (int i = 0; i < 2; ++i) {
        const auto code = Shader(i ? "vs_image.cso" : "vs_dance.cso");
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = root.Get();
        pd.VS = { code.data(), code.size() };
        pd.InputLayout = { native.data(), (UINT)native.size() };
        pd.SampleMask = ~0u;
        pd.RasterizerState = { D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE };
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.SampleDesc.Count = 1;
        REQUIRE(SUCCEEDED(gpu.device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso[i]))));
        shader_desc vs{};
        vs.code = code.data();
        vs.code_size = code.size();
        const pipeline_subobject parts[] = { { pipeline_subobject_type::vertex_shader, 1, &vs },
            { pipeline_subobject_type::input_layout, (uint32_t)shown.size(), shown.data() } };
        g_pipelines.Register(nullptr, { kLayout }, 2, parts, { reinterpret_cast<uint64_t>(pso[i].Get()) });
        uint32_t bytes[2]{};
        REQUIRE(g_pipelines.VsCbufferBytes(reinterpret_cast<uint64_t>(pso[i].Get()), 3, bytes[0]) &&
            g_pipelines.VsCbufferBytes(reinterpret_cast<uint64_t>(pso[i].Get()), 4, bytes[1]));
        CHECK(bytes[0] == kBoneCBBytes && bytes[1] == (i ? 0 : kBoneCBBytes));
    }
    for (const Character* c : kinds) meshes.push_back(std::make_unique<Mesh>(gpu, *c));
    for (Recorder& r : passes) {
        REQUIRE(SUCCEEDED(
            gpu.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&r.allocator))));
        REQUIRE(SUCCEEDED(gpu.device->CreateCommandList(
            0, D3D12_COMMAND_LIST_TYPE_DIRECT, r.allocator.Get(), nullptr, IID_PPV_ARGS(&r.list))));
        r.list->Close();
        r.api = std::make_unique<FakeApi>(r.list.Get());
    }
    for (uint32_t i = 0; i < kThreads; ++i) threads.emplace_back([this] {
        for (;;) {
            begin.arrive_and_wait();
            for (uint32_t pass; (pass = next.fetch_add(1)) < kPasses;) Record(pass);
            end.arrive_and_wait();
        }
    });
    for (auto& t : threads) t.detach();
}

void Stage::Record(uint32_t pass)
{
    Recorder& r = passes[pass];
    command_list* const list = r.api->List();
    r.allocator->Reset();
    r.list->Reset(r.allocator.Get(), nullptr);
    CmdBlock& b = *g_command_lists.Block(list);
    b.gfx_root = {}; // on_reset_command_list
    b.gfx = {};
    b.cbv = {};
    std::ranges::fill(r.believed, 0);
    const bool image = pass == kImagePass;
    r.list->SetPipelineState(pso[image].Get());
    b.gfx.gfx_pso = reinterpret_cast<uint64_t>(pso[image].Get());
    r.list->SetGraphicsRootSignature(root.Get());
    b.gfx_root.layout = b.gfx_layout = kLayout;
    r.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    r.list->SetGraphicsRootUnorderedAccessView(kSeen, seen->GetGPUVirtualAddress());
    std::vector<std::pair<const Actor*, uint32_t>> order; // every pass has its own
    for (const Actor& a : actors)
        for (uint32_t s = 0; s < a.now.size(); ++s) order.push_back({ &a, s });
    std::shuffle(order.begin(), order.end(), std::mt19937(frame * kPasses + pass));
    for (const auto& [a, s] : order) {
        const Mesh& m = *a->mesh;
        const uint32_t count = (uint32_t)m.who.mesh.positions.size();
        const D3D12_GPU_VIRTUAL_ADDRESS va = m.pool->GetGPUVirtualAddress();
        const D3D12_VERTEX_BUFFER_VIEW views[] = { { va, count * 12, 12 }, { va + m.skin, count * 16, 16 } };
        const D3D12_INDEX_BUFFER_VIEW ib{ m.indices->GetGPUVirtualAddress(),
            (UINT)m.who.mesh.indices.size() * 4, DXGI_FORMAT_R32_UINT };
        r.list->IASetVertexBuffers(0, 1, &views[0]);
        r.list->IASetVertexBuffers(4, 1, &views[1]);
        r.list->IASetIndexBuffer(&ib);
        static_cast<BoundBuffer&>(b.gfx.vb[0]) = BoundBuffer(va, m.pool.Get(), 0);
        b.gfx.vb[0].stride = 12;
        static_cast<BoundBuffer&>(b.gfx.vb[4]) = BoundBuffer(va + m.skin, m.pool.Get(), m.skin);
        b.gfx.vb[4].stride = 16;
        b.gfx.vb[6].res = a->keys;
        static_cast<BoundBuffer&>(b.gfx.ib) = BoundBuffer(ib.BufferLocation, m.indices.Get(), 0);
        b.gfx.ib.index_bytes = 4;
        GameSet(r, kObject, heap.res.Get(), a->object);
        GameSet(r, kPrev, heap.res.Get(), image ? a->now[s] : a->prev[s]);
        GameSet(r, kNow, heap.res.Get(), image ? a->object : a->now[s]);
        r.list->SetGraphicsRoot32BitConstant(kWhere, pass * vertices + a->first, 0);
        const auto& range = m.who.ranges[s];
        MiraDx12::BeforeDrawIndexed(list, range.count, range.first, range.base);
        r.list->DrawIndexedInstanced(range.count, 1, range.first, range.base, 0);
        // What the Mods and the scripts read now, and what the copies of a character are known by.
        const RootCbvBind& bound = b.cbv.binds[image ? kPrev : kNow];
        const uint64_t game = heap.res->GetGPUVirtualAddress() + a->now[s];
        swapped += bound.va != game;
        wrong += MiraDx12::StageBehind(list, bound).va != game || b.gfx_root.value[image ? kPrev : kNow] != bound.va ||
            (image && b.cbv.binds[kNow].va != heap.res->GetGPUVirtualAddress() + a->object);
    }
    r.list->Close();
}

void Stage::Step()
{
    if (!vertices) {
        for (Actor& a : actors) {
            a.first = vertices;
            vertices += a.mesh->Vertices();
        }
        seen = gpu.Buffer(D3D12_HEAP_TYPE_DEFAULT, (uint64_t)vertices * 24 * kPasses,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    }
    ++frame;
    heap.Begin(frame);
    for (Actor& a : actors) {
        const Character& who = a.mesh->who;
        const float world[64] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, a.at.x, a.at.y, a.at.z, 1 };
        a.object = heap.Push(world, sizeof world);
        const auto before = std::move(a.game);
        a.game = who.fill(who.pose(who.idle((float)frame / 60 + a.phase)));
        a.prev = a.now;
        a.now.clear();
        for (const auto& table : a.game) a.now.push_back(heap.Push(table[0].m, kBoneCBBytes));
        if (before.empty()) a.prev = a.now;
        else if (copies)
            for (size_t s = 0; s < before.size(); ++s) a.prev[s] = heap.Push(before[s][0].m, kBoneCBBytes);
    }
    next = swapped = wrong = 0;
    begin.arrive_and_wait();
    end.arrive_and_wait();
}

std::vector<float> Stage::Seen()
{
    std::vector<ID3D12CommandList*> lists;
    for (Recorder& r : passes) lists.push_back(r.list.Get());
    gpu.queue->ExecuteCommandLists((UINT)lists.size(), lists.data());
    const auto bytes =
        gpu.Bytes(seen.Get(), (uint64_t)vertices * 24 * kPasses, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    std::vector<float> out(bytes.size() / 4);
    memcpy(out.data(), bytes.data(), bytes.size());
    return out;
}

std::string Command(std::initializer_list<std::string> words)
{
    const std::vector<std::string> list(words);
    const auto r = Mira::StageCommand(list);
    return r.error ? std::string("error ") + r.error : r.fields;
}

// Where the game's own tables put a vertex.
Vec3 Bent(const Actor& a, uint32_t v)
{
    const auto& m = a.mesh->who.mesh;
    size_t s = 0;
    const auto& ranges = a.mesh->who.ranges;
    for (; s < ranges.size(); ++s)
        if (std::find(m.indices.begin() + ranges[s].first, m.indices.begin() + ranges[s].first + ranges[s].count, v) !=
            m.indices.begin() + ranges[s].first + ranges[s].count)
            break;
    Vec3 to{};
    if (s == ranges.size()) return to;
    for (int k = 0; k < 8; ++k)
        if (m.weights[v][k]) to = to + mira::rig::transform(a.game[s][m.bones[v][k]], m.positions[v]) * (m.weights[v][k] / 255.f);
    return to;
}

// A command list whose device has one descriptor table, with views of buffers.
struct ListWithViews {
    const void* const* table;
    IUnknown* native;
    const void* const* device_table;
    ComPtr<ID3D12DescriptorHeap> heap;
    uint32_t step;
    std::vector<resource_view_desc> views;
    device* Device() { return reinterpret_cast<device*>(&device_table); }
    static ListWithViews& Of(const void* self)
    {
        return *reinterpret_cast<ListWithViews*>((uint8_t*)self - offsetof(ListWithViews, device_table));
    }
    ListWithViews(Gpu& gpu, ID3D12GraphicsCommandList* list)
        : native(list)
    {
        static const void* s_list[] = { FakeApi(list).table[0], nullptr, nullptr,
            reinterpret_cast<const void*>(+[](ListWithViews* self) { return self->Device(); }) };
        // By their places among the virtual functions of reshade::api::device.
        static const void* s_device[28]{};
        s_device[14] = reinterpret_cast<const void*>(+[](const void* self, resource_view_desc* out, uint64_t view) {
            ListWithViews& l = Of(self);
            return &(*out = l.views[(view - l.heap->GetCPUDescriptorHandleForHeapStart().ptr) / l.step]);
        });
        s_device[27] = reinterpret_cast<const void*>(+[](const void* self, uint64_t, uint32_t binding, uint32_t,
                                                        descriptor_heap* heap, uint32_t* offset) {
            heap->handle = reinterpret_cast<uint64_t>(Of(self).heap.Get());
            *offset = binding;
        });
        table = s_list;
        device_table = s_device;
        const D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8 };
        REQUIRE(SUCCEEDED(gpu.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap))));
        step = gpu.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_descriptors.views_.init(gpu.device.Get());
    }
    void View(ID3D12Resource* res, format as, uint64_t first, uint64_t count)
    {
        const uint32_t slot = (uint32_t)views.size();
        const uint64_t view = heap->GetCPUDescriptorHandleForHeapStart().ptr + (uint64_t)slot * step;
        const uint64_t va = res->GetGPUVirtualAddress();
        const uint32_t bytes = (uint32_t)res->GetDesc().Width;
        g_resources.Add(va, bytes, res);
        g_descriptors.views_.put(view, { bytes, res, va, false, view, true });
        FlatHeapMap::set_at(FlatHeapMap::at(g_descriptors.heaps_.enter(reinterpret_cast<uint64_t>(heap.Get())), slot), view,
            g_descriptors.views_.current_seq(), g_frame_id, 1, nullptr);
        views.push_back({ as, first, count });
    }
};

uint16_t Half(float v)
{
    const auto bits = std::bit_cast<uint32_t>(v);
    const int exponent = int(bits >> 23 & 255) - 112;
    return uint16_t((bits >> 16 & 0x8000) | (exponent <= 0 ? 0 : uint32_t(exponent) << 10 | (bits >> 13 & 1023)));
}
} // namespace

void TestDance(bool hardware)
{
    Gpu gpu(hardware);
    namespace fs = std::filesystem;
    const fs::path root = Scripts(gpu, "dance", { { "d3dx.ini", "[System]\ncheck_foreground_window = 0\n" },
        { "mira-stage.ini", "[stage]\nenabled=on\nfade=0.05\nloop=on\n" } });
    auto motion = synthetic::dance_motion(1);
    motion.morphs["\xe3\x81\x82"].keys = { { 0, .8f }, { 240, .8f } };
    synthetic::save_vmd(root / "MMD" / "1 Solo" / "motion.vmd", motion);

    const auto styles = synthetic::styles();
    static const Character tall(styles[0]), girl(styles[1]), man(styles[2]);
    Stage game(gpu, { &tall, &girl, &man });
    game.actors = { { game.meshes[0].get(), { 1000, 0, 100 }, 0 }, { game.meshes[0].get(), { 1000, 90, 100 }, 4.1f },
        { game.meshes[1].get(), { 900, 0, 100 }, 1.7f }, { game.meshes[2].get(), { 900, 90, 100 }, 2.9f } };
    const auto frame = [&] {
        game.Step();
        CHECK(!game.wrong);
        ID3D12CommandQueue* const queue = gpu.queue.Get();
        GpuProgressTick(gpu.device.Get(), &queue, 1);
        Frame(gpu);
    };
    const auto until = [&](auto done, int frames) {
        for (int i = 0; i < frames && !done(); ++i) {
            frame();
            if (i % 4 == 0) Sleep(1);
        }
        return done();
    };
    const auto dancing = [&](std::vector<float>& all, const Actor& a, uint32_t pass) {
        float most = 0;
        for (uint32_t v = 0; v < a.mesh->Vertices(); v += 97) {
            const float* const p = game.At(all, pass, a) + v * 6;
            const Vec3 to = Bent(a, v);
            most = (std::max)(most, mira::math::distance({ p[0], p[1], p[2] }, to));
        }
        return most;
    };
    const auto draws = [&] {
        uint32_t n = 0;
        for (const Actor& a : game.actors) n += (uint32_t)a.now.size() * kPasses;
        return n;
    };

    CHECK(Command({ "status" }) == "error not_ready");
    // Every fourth frame is looked at while nobody dances.
    int looked = 0;
    for (int i = 0; i < 8; ++i) {
        frame();
        looked += (MiraDx12::g_watch.load() & MiraDx12::kWatchStage) != 0;
    }
    CHECK(looked == 2);
    CHECK(until([&] {
        const auto c = Command({ "cast" });
        size_t ready = 0;
        for (size_t at = 0; (at = c.find("\"ready\"", at)) != c.npos; ++at) ++ready;
        return ready == 4;
    }, 60000)); // on threads of the lowest priority, which a busy computer leaves little for
    puts(("  " + Command({ "cast" })).c_str());
    for (int i = 0; i < 10; ++i) frame();
    MiraDx12::TakeStageCost();
    for (int i = 0; i < 100; ++i) frame();
    MiraDx12::StageCost cost = MiraDx12::TakeStageCost();
    printf("  nobody dances: %.1f draws looked at, %.1f tables read, in %.1f us a frame, the longest %.1f us\n",
        cost.looks / 100., cost.tables / 100., cost.us / 100, cost.longest);
    CHECK(!cost.tables && !cost.written && !game.swapped);

    // One of two that share a mesh dances.
    const std::string status = Command({ "status" });
    const size_t at = status.find("\"library\":");
    REQUIRE(at != status.npos);
    CHECK(Command({ "play", status.substr(at + 10, status.find(',', at) - at - 10), "0" }).empty());
    CHECK(until([&] { return game.swapped > 0; }, 2000));
    for (int i = 0; i < 90; ++i) frame();
    game.Step();
    auto all = game.Seen();
    uint32_t who = 0, many = 0;
    for (uint32_t i = 0; i < 4; ++i) {
        const float moved = dancing(all, game.actors[i], 1);
        if (moved > 1) who = i, ++many;
        else CHECK(moved < .01f);
        for (uint32_t pass = 0; pass < kPasses; ++pass) CHECK((dancing(all, game.actors[i], pass) > 1) == (moved > 1));
    }
    CHECK(many == 1 && who < 4);
    CHECK(game.swapped == (uint32_t)game.actors[who].now.size() * kPasses);
    Frame(gpu);

    // A double stands beside it, in the very same pose in every frame. It does not get the dance, and takes none away.
    const uint32_t lead = who < 2 ? who : 0;
    game.actors[1 - lead].phase = game.actors[lead].phase;
    for (int i = 0; i < 200; ++i) {
        frame();
        CHECK(game.swapped == (uint32_t)game.actors[who].now.size() * kPasses);
    }
    game.Step();
    all = game.Seen();
    for (uint32_t i = 0; i < 4; ++i)
        for (uint32_t pass = 0; pass < kPasses; ++pass) CHECK((dancing(all, game.actors[i], pass) > 1) == (i == who));
    Frame(gpu);

    // All four. Every pass shows the same picture, and what it had for last frame's is what last frame showed.
    CHECK(Command({ "option", "squad", "on" }).empty());
    for (int i = 0; i < 90; ++i) frame();
    for (const bool copies : { true, false }) { // with the double, and then without
        game.copies = copies;
        if (!copies) game.actors[1 - lead].phase += 2.4f;
        for (int i = 0; i < 8; ++i) frame();
        std::vector<float> last;
        for (int i = 0; i < 4; ++i) {
            game.Step();
            CHECK(!game.wrong && game.swapped == draws());
            all = game.Seen();
            for (const Actor& a : game.actors) {
                CHECK(dancing(all, a, 0) > 1);
                const size_t bytes = (size_t)a.mesh->Vertices() * 24;
                const float* const shown = game.At(all, 0, a);
                for (uint32_t pass = 1; pass < kImagePass; ++pass) CHECK(!memcmp(shown, game.At(all, pass, a), bytes));
                bool same = true, smooth = true;
                for (uint32_t v = 0; v < a.mesh->Vertices(); ++v) {
                    same &= !memcmp(shown + v * 6, game.At(all, kImagePass, a) + v * 6, 12);
                    if (!last.empty()) smooth &= !memcmp(shown + v * 6 + 3, game.At(last, 0, a) + v * 6, 12);
                }
                CHECK(same);
                CHECK(smooth);
            }
            last = all;
            ID3D12CommandQueue* const queue = gpu.queue.Get();
            GpuProgressTick(gpu.device.Get(), &queue, 1);
            Frame(gpu);
        }
    }
    MiraDx12::TakeStageCost();
    double step = 0;
    for (int i = 0; i < 300; ++i) {
        game.Step();
        ID3D12CommandQueue* const queue = gpu.queue.Get();
        GpuProgressTick(gpu.device.Get(), &queue, 1);
        step += Frame(gpu);
    }
    cost = MiraDx12::TakeStageCost();
    printf("  four dance: %.0f draws looked at, %.1f tables read (%.1f KB) and %.1f written in %.1f us a frame on all "
           "recording threads, %.2f us of them waiting, the longest draw %.1f us; the step %.3f ms\n",
        cost.looks / 300., cost.tables / 300., cost.bytes / 1024. / 300, cost.written / 300., cost.us / 300,
        cost.waited / 300, cost.longest, step / 300);

    // Expressions: the block of weights the shader of the shape keys reads, through a face named in the file.
    {
        mira::stage::FaceBlock block{};
        for (uint32_t i = 0; i < 128; ++i) block.places[i] = (std::min)(i, 40u) * 100;
        block.weights[3] = .25f;
        char text[200];
        snprintf(text, sizeof text, "[face %016llx]\n\xe3\x81\x82 = 3\n", (unsigned long long)mira::stage::face_key(block));
        std::ofstream(root / "MMD" / "faces.ini", std::ios::binary) << text;
        Mira::StageReload();
        pipeline_layout_param params[2];
        params[0] = pipeline_layout_param(
            descriptor_range{ 0, 0, 0, 1, shader_stage::all_compute, 1, descriptor_type::constant_buffer });
        params[1] = pipeline_layout_param(
            descriptor_range{ 0, 0, 0, 1, shader_stage::all_compute, 1, descriptor_type::unordered_access_view });
        g_layouts.Register(2, params, kFaceLayout);
        const auto result = gpu.Buffer(D3D12_HEAP_TYPE_DEFAULT, 4096, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        g_resources.Add(result->GetGPUVirtualAddress(), 4096, result.Get());
        Stage::Recorder& r = game.passes[0];
        command_list* const list = r.api->List();
        CmdBlock& b = *g_command_lists.Block(list);
        SkU0Ident u0;
        u0.shapekey = true;
        bool changed = false;
        for (int i = 0; i < 60 && !changed; ++i) {
            frame();
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), nullptr);
            b.cmp_root = {};
            b.cmp_root.layout = b.cmp_layout = kFaceLayout;
            b.gfx.root[1].res = result.Get();
            b.gfx.vb[6].res = result.Get();
            const uint64_t offset = game.heap.Push(&block, sizeof block);
            const RootCbvBind own{ game.heap.res.Get(), game.heap.res->GetGPUVirtualAddress() + offset, offset,
                RootCbvBind::kToEnd };
            r.list->SetComputeRootSignature(game.root.Get());
            MiraDx12::BindRootCbv(list, 0, own, true);
            MiraDx12::StageShapeKeys(list, u0);
            mira::stage::FaceBlock read;
            const RootCbvBind bound = b.cbv.binds[0];
            CHECK(g_game_cbs.Snapshot(bound.res, bound.va, reinterpret_cast<uint8_t*>(&read), sizeof read) == sizeof read);
            changed = bound.va != own.va;
            if (changed) {
                CHECK(std::abs(read.weights[3] - .8f) < .01f && !memcmp(read.places, block.places, sizeof block.places));
                MiraDx12::StageShapeKeys(list, u0); // the game believes its own is still bound
                CHECK(b.cmp_root.value[0] != own.va && b.stage[2].game.va == own.va);
            }
            r.list->Close();
        }
        CHECK(changed);
    }

    // One that no file describes: what its keys do is read back from the shader's buffers, and they are guessed.
    {
        const auto& made = game.actors[2].mesh->face;
        const auto guesses = mira::stage::guess_expressions(made.shape);
        const auto open = std::ranges::find(guesses, std::string("\xe3\x81\x82"), &mira::stage::Guess::expression);
        REQUIRE(open != guesses.end() && open->confidence > mira::stage::sureEnough);
        constexpr uint32_t kBefore = 100, kOffset = 16; // entries of another batch, and before the views begin
        std::vector<uint32_t> ids(kOffset + kBefore);
        std::vector<uint16_t> moves((kOffset + kBefore) * 6);
        for (size_t i = 0; i < made.shape.vertices.size(); ++i) {
            ids.push_back(made.shape.vertices[i] + game.actors[2].mesh->Vertices());
            const auto& d = made.shape.moves[i];
            for (const float v : { d.x, d.y, d.z, 0.f, 0.f, 0.f }) moves.push_back(Half(v));
        }
        const auto id_buffer = gpu.Filled(ids.data(), ids.size() * 4);
        const auto move_buffer = gpu.Filled(moves.data(), moves.size() * 2);
        const auto result = gpu.Buffer(D3D12_HEAP_TYPE_DEFAULT, 4096, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        g_resources.Add(result->GetGPUVirtualAddress(), 4096, result.Get());
        pipeline_layout_param params[3];
        params[0] = pipeline_layout_param(
            descriptor_range{ 0, 0, 0, 1, shader_stage::all_compute, 1, descriptor_type::constant_buffer });
        params[1] = pipeline_layout_param(
            descriptor_range{ 0, 0, 0, 1, shader_stage::all_compute, 1, descriptor_type::unordered_access_view });
        const descriptor_range views{ 0, 0, 0, 2, shader_stage::all_compute, 1, descriptor_type::shader_resource_view };
        params[2] = pipeline_layout_param(1, &views);
        g_layouts.Register(3, params, kKeysLayout);
        Stage::Recorder& r = game.passes[0];
        ListWithViews list(gpu, r.list.Get());
        list.View(id_buffer.Get(), format::r32_uint, kOffset, ids.size() - kOffset);
        list.View(move_buffer.Get(), format::r16_float, kOffset * 6, moves.size() - kOffset * 6);
        command_list* const api = reinterpret_cast<command_list*>(&list);
        mira::stage::FaceBlock block{};
        std::ranges::copy(made.shape.places, block.places);
        const float first = (float)kBefore;
        memcpy(&block.rest[5], &first, 4);
        block.weights[open->keys[0].key] = .3f;
        game.actors[2].keys = result.Get();
        float shown = 0;
        int waited = 0;
        SkU0Ident u0;
        u0.shapekey = true;
        for (; waited < 20000 && std::abs(shown - .8f) > .01f; ++waited) {
            frame();
            r.allocator->Reset();
            r.list->Reset(r.allocator.Get(), nullptr);
            CmdBlock& b = *g_command_lists.Block(api);
            b.cmp_root = {};
            b.cmp_root.layout = b.cmp_layout = kKeysLayout;
            b.gfx.root[1].res = result.Get();
            b.gfx.root[2].ctable = { 0x77 };
            const uint64_t offset = game.heap.Push(&block, sizeof block);
            const RootCbvBind own{ game.heap.res.Get(), game.heap.res->GetGPUVirtualAddress() + offset, offset,
                RootCbvBind::kToEnd };
            r.list->SetComputeRootSignature(game.root.Get());
            MiraDx12::BindRootCbv(api, 0, own, true);
            MiraDx12::StageShapeKeys(api, u0);
            mira::stage::FaceBlock read;
            const RootCbvBind bound = b.cbv.binds[0];
            CHECK(g_game_cbs.Snapshot(bound.res, bound.va, reinterpret_cast<uint8_t*>(&read), sizeof read) == sizeof read);
            shown = read.weights[open->keys[0].key];
            r.list->Close();
            Sleep(1);
        }
        printf("  a face is understood %d frames after it was first seen, its \"a\" stands at %.3f\n", waited, shown);
        CHECK(waited && std::abs(shown - .8f) < .01f && Has(Command({ "faces" }), "\"by\":\"guess\""));
        // What a tool decides about it is kept beside WWMI, and the file is one of those that are read again.
        char key[20];
        snprintf(key, sizeof key, "%016llx", (unsigned long long)mira::stage::face_key(block));
        CHECK(Command({ "face", "accept", key, "\xe3\x81\x82" }).empty() && fs::exists(root / "mira-faces.ini"));
        game.actors[2].keys = nullptr;
    }

    // Settings that are read again while they dance.
    std::ofstream(root / "mira-stage.ini") << "[stage]\nenabled=on\nfade=0.05\nloop=on\nspeed=1.5\nstride=0.5\ncloth=live\ngame_volume=1\n";
    Mira::StageReload();
    const std::string options = Command({ "options" });
    CHECK(Has(options, "\"speed\":1.5") && Has(options, "\"stride\":0.5") && Has(options, "\"cloth\":\"live\"") &&
        Has(options, "\"game_volume\":1"));
    for (int i = 0; i < 60; ++i) frame();
    CHECK(game.swapped == draws());

    CHECK(Command({ "stop" }).empty());
    CHECK(until([&] { return !game.swapped; }, 200));
    game.Step();
    all = game.Seen();
    for (const Actor& a : game.actors) CHECK(dancing(all, a, 0) < .01f);
    Frame(gpu);
    CHECK(Command({ "off" }).empty());
    frame();
    CHECK(!(MiraDx12::g_watch.load() & MiraDx12::kWatchStage));

    // Everybody stands still, with the stage switched off: every pass, and what it has for last frame's.
    for (int i = 0; i < 5; ++i) frame();
    game.copies = true;
    Mira::Stage()->hold(true);
    for (int i = 0; i < 4; ++i) frame();
    CHECK(MiraDx12::g_watch.load() & MiraDx12::kWatchStage);
    game.Step();
    auto posed = game.Seen();
    CHECK(game.swapped == draws());
    Frame(gpu);
    const auto apart = [&](std::vector<float>& now, const Actor& a, uint32_t pass, uint32_t which) {
        float most = 0;
        for (uint32_t v = 0; v < a.mesh->Vertices(); ++v)
            for (uint32_t k = 0; k < 3; ++k)
                most = (std::max)(most, std::abs(game.At(posed, 0, a)[v * 6 + k] - game.At(now, pass, a)[v * 6 + which * 3 + k]));
        return most;
    };
    for (int i = 0; i < 60; ++i) frame();
    MiraDx12::TakeStageCost();
    float gone = 0;
    for (int i = 0; i < 10; ++i) {
        game.Step();
        CHECK(!game.wrong && game.swapped == draws());
        all = game.Seen();
        for (const Actor& a : game.actors) {
            for (uint32_t pass = 0; pass <= kImagePass; ++pass) CHECK(apart(all, a, pass, 0) == 0);
            for (uint32_t pass = 0; pass < kImagePass; ++pass) CHECK(apart(all, a, pass, 1) == 0);
            gone = (std::max)(gone, dancing(all, a, 0));
        }
        Frame(gpu);
    }
    cost = MiraDx12::TakeStageCost();
    printf("  four stand still while the game goes on by %.1f cm: %.1f tables read and %.1f written in %.1f us a frame\n",
        gone, cost.tables / 10., cost.written / 10., cost.us / 10);
    CHECK(gone > 1 && !cost.tables && !cost.written);
    Mira::Stage()->hold(false);
    frame();
    game.Step();
    all = game.Seen();
    for (const Actor& a : game.actors) CHECK(dancing(all, a, 0) < .01f && apart(all, a, 0, 1) == 0);
    Frame(gpu);
    for (int i = 0; i < 3; ++i) frame();
    CHECK(!(MiraDx12::g_watch.load() & MiraDx12::kWatchStage) && !game.swapped);
    MiraDx12::StageShutdown();
    CHECK(Command({ "status" }) == "error not_ready");
}
