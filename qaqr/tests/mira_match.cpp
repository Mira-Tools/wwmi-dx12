// A skinned mesh of a made-up game before and after an update that exported it again, drawn from pooled buffers in
// default heaps of the software adapter: the scripts for the old one are to find it, and only those that fit it.
#include "mira.h"
#include "../../reshade_addon/draw/draw_context.h"
#include "../../reshade_addon/hooks/cmd_bind_hooks.h"
#include "../../reshade_addon/hooks/command_list_registry.h"
#include "../../reshade_addon/hooks/pipeline_registry.h"
#include "../../reshade_addon/shapekeys/shapekey_chain.h"
#include "../../reshade_addon/mods/layout_registry.h"
#include "Mira/Match.h"
#include <array>
#include <chrono>
#include <numeric>
#include <thread>

namespace {
constexpr uint32_t kParts = 4;
using Cut = std::array<uint32_t, kParts>; // the indices of each part
constexpr Cut kPlain = { 6000, 900, 12000, 3000 };
constexpr Cut kShaped = { 4200, 900, 9000, 3300 }; // another one: who shares all parts is nobody's for certain
constexpr uint32_t kBones[kParts] = { 104, 7, 57, 201 };
constexpr uint32_t kPerPart = 700; // vertices
constexpr uint64_t kPso = 0x5150;

uint32_t First(const Cut& cut, uint32_t part)
{
    return std::accumulate(cut.begin(), cut.begin() + part, 0u);
}

// The hash Direct3D 11's runtime gives a vertex buffer: its contents, then its description.
uint32_t HashOf(const std::vector<uint8_t>& data)
{
    const uint32_t desc[6] = { (uint32_t)data.size(), 0, 9, 0, 0, 0 }; // DEFAULT, VERTEX_BUFFER | SHADER_RESOURCE
    return PortApi::Crc32c(PortApi::Crc32c(0, data.data(), data.size()), desc, sizeof desc);
}

// Streams one after the other, each from a 256-byte boundary, as the game lays them out.
struct Mesh {
    Cut cut;
    ComPtr<ID3D12Resource> pool, indices, keys;
    uint32_t hash = 0;
    uint64_t stream[3]{};
    uint32_t stride[3] = { 12, 8, 8 };

    Mesh(Gpu& gpu, uint8_t salt, bool told, const Cut& parts = kPlain)
        : cut(parts)
    {
        constexpr uint32_t vertices = kParts * kPerPart;
        std::vector<uint8_t> positions(vertices * 12), other(vertices * 8), blend(vertices * 8);
        for (size_t i = 0; i < positions.size(); ++i) positions[i] = (uint8_t)(i * 31 + salt);
        for (uint32_t v = 0; v < vertices; ++v) {
            const uint32_t part = v / kPerPart;
            uint8_t* const b = &blend[v * 8];
            b[1] = (uint8_t)(v % kPerPart == 333 ? kBones[part] - 1 : 0);
            b[4] = 200;
            b[5] = 55;
        }
        hash = HashOf(positions);
        std::vector<uint8_t> all(1024, 0xCD); // another mesh of the pool lies before this one
        uint64_t at[3];
        int n = 0;
        for (const auto* s : { &positions, &other, &blend }) {
            at[n++] = all.size();
            all.insert(all.end(), s->begin(), s->end());
            all.resize((all.size() + 255) & ~size_t(255), 0xEE);
        }
        all.resize(all.size() + 4096, 0xCD);
        pool = gpu.Filled(all.data(), all.size());
        for (int i = 0; i < 3; ++i) stream[i] = pool->GetGPUVirtualAddress() + at[i];
        std::vector<uint32_t> ib;
        for (uint32_t part = 0; part < kParts; ++part)
            for (uint32_t i = 0; i < cut[part]; ++i) ib.push_back(part * kPerPart + i % kPerPart);
        indices = gpu.Filled(ib.data(), ib.size() * 4);
        if (told) keys = gpu.Filled(std::vector<uint8_t>(vertices * 12).data(), vertices * 12);
    }
    void Bind(const void* list) const
    {
        CmdState& st = g_command_lists.Gfx(list);
        st = {};
        st.gfx_pso = kPso;
        st.skinned = true;
        const int slots[3] = { 0, 1, 4 };
        for (int i = 0; i < 3; ++i) {
            VertexBind& b = st.vb[slots[i]];
            b.va = stream[i];
            b.res = pool.Get();
            b.stride = stride[i];
        }
        st.ib.va = indices->GetGPUVirtualAddress();
        st.ib.res = indices.Get();
        st.ib.index_bytes = 4;
        if (!keys) return;
        // What the bind hook writes down for a whole buffer.
        const uint64_t offset = 0;
        const resource buffer{ reinterpret_cast<uint64_t>(keys.Get()) };
        const uint32_t size = 12;
        on_bind_vertex_buffers((command_list*)list, 6, 1, &buffer, &offset, &size);
    }
};

// The game's recording thread for a frame.
void Draw(const Mesh& mesh, const void* list = &kPlain)
{
    mesh.Bind(list);
    for (uint32_t i = 0; i < kParts; ++i)
        MiraDx12::BeforeDrawIndexed((command_list*)list, mesh.cut[i], First(mesh.cut, i), 0);
}

std::string Part(const char* name, uint32_t hash, const Cut& cut, uint32_t part, uint32_t bones)
{
    char text[512];
    snprintf(text, sizeof text,
        "[TextureOverrideComponent%u]\nhash = %08x\nmatch_first_index = %u\nmatch_index_count = %u\n"
        "$\\WWMIv1\\vg_offset = 0\n$\\WWMIv1\\vg_count = %u\n$\\check\\%s = $\\check\\%s + 1\n",
        part, hash, First(cut, part), cut[part], bones, name, name);
    return text;
}

int Sections(uint32_t hash, uint32_t part)
{
    auto info = PortApi::ModDraw{ true, kPlain[part], First(kPlain, part), 0, 1, 0, true }.Info();
    const int n = PortApi::DispatchTextureOverride(hash, &info);
    PortApi::RunPendingPost();
    return n;
}

uint32_t Ran(const wchar_t* name)
{
    return (uint32_t)PortApi::GetVarNs(L"check", name, -1.f);
}

// The game's shape key loader: constants in an upload heap at compute b0.
void Shapes(Gpu& gpu, const void* list, uint32_t hash, uint32_t checksum)
{
    static ComPtr<ID3D12Resource> cb = gpu.Buffer(D3D12_HEAP_TYPE_UPLOAD, 4096, D3D12_RESOURCE_STATE_GENERIC_READ);
    uint32_t* rows = nullptr;
    REQUIRE(SUCCEEDED(cb->Map(0, nullptr, reinterpret_cast<void**>(&rows))));
    memset(rows, 0, 4096);
    rows += 256 / 4;
    rows[0] = checksum - 30;
    rows[1] = rows[2] = rows[3] = 10;
    rows[65 * 4 + 1] = 0;
    cb->Unmap(0, nullptr);
    g_command_lists.CmpLayout(list) = 0x1A;
    auto& bind = g_command_lists.Cbv(list).binds[2];
    bind.res = cb.Get();
    bind.va = cb->GetGPUVirtualAddress() + 256;
    SkU0Ident u0;
    u0.shapekey = true;
    u0.desc = hash;
    MiraDx12::NoteShapeKeys((command_list*)list, u0);
}
} // namespace

void TestMatch()
{
    Gpu gpu;
    const Mesh old(gpu, 1, false), told(gpu, 7, true), untold(gpu, 9, false);
    const Mesh shaped_old(gpu, 20, true, kShaped), shaped(gpu, 21, true, kShaped);
    CHECK(old.hash != told.hash && told.hash != untold.hash);
    constexpr uint32_t kShapeBuffer = 0xABCD0123;

    // A pipeline whose vertices have bones, and the layout of the shape key loader.
    const uint8_t code[64] = { 'v' };
    shader_desc vs{};
    vs.code = code;
    vs.code_size = sizeof code;
    input_element elements[] = { { 0, "ATTRIBUTE", 0, format::r32g32b32_float, 0, 0, 12, 0 },
        { 1, "ATTRIBUTE", 1, format::r8g8b8a8_unorm, 1, 0, 8, 0 },
        { 3, "ATTRIBUTE", 3, format::r8g8b8a8_uint, 4, 0, 8, 0 },
        { 4, "ATTRIBUTE", 4, format::r8g8b8a8_unorm, 4, 4, 8, 0 } };
    const pipeline_subobject parts[] = { { pipeline_subobject_type::vertex_shader, 1, &vs },
        { pipeline_subobject_type::input_layout, (uint32_t)std::size(elements), elements } };
    g_pipelines.Register(nullptr, { 1 }, 2, parts, { kPso });
    REQUIRE(g_pipelines.Skinned(kPso));
    pipeline_layout_param params[3];
    for (auto& p : params) p = pipeline_layout_param(constant_range{ 0, 9, 0, 1 });
    params[2] = pipeline_layout_param(
        descriptor_range{ 0, 0, 0, 1, shader_stage::all_compute, 1, descriptor_type::constant_buffer });
    g_layouts.Register(3, params, 0x1A);

    // Three scripts: one that fits, one that expects other bones, one for a mesh with shape keys.
    std::string fits = "namespace = fits\n", bones = "namespace = bones\n", shapes = "namespace = shapes\n";
    for (uint32_t i = 0; i < kParts; ++i) {
        fits += Part("fits", old.hash, kPlain, i, kBones[i]);
        bones += Part("bones", old.hash, kPlain, i, kBones[i] + (i == 2));
        shapes += Part("shapes", shaped_old.hash, kShaped, i, kBones[i]);
    }
    char text[400];
    snprintf(text, sizeof text,
        "[Constants]\nglobal $checksum = 1234\n[TextureOverrideShapeKeyOffsets]\nhash = %08x\nrun = "
        "CommandListSetupShapeKeys\n[CommandListSetupShapeKeys]\n$\\WWMIv1\\shapekey_checksum = $checksum\n"
        "[TextureOverrideSkin]\nhash = 55556666\n$\\check\\skin = 1\n",
        kShapeBuffer);
    shapes += text;
    const auto root = Scripts(gpu, "match",
        { { "d3dx.ini", "[System]\ncheck_foreground_window = 0\nconfig_initialization_delay = 0\n[Include]\n"
                        "include = core.ini\ninclude = check.ini\ninclude_recursive = Mods\n" },
            { "core.ini", "namespace = WWMIv1\n[Constants]\nglobal $vg_offset = 0\nglobal $vg_count = 0\n"
                          "global $shapekey_checksum = 0\n" },
            { "check.ini", "namespace = check\n[Constants]\nglobal $fits = 0\nglobal $bones = 0\n"
                           "global $shapes = 0\nglobal $skin = 0\n" },
            { "Mods/a/fits.ini", fits }, { "Mods/b/bones.ini", bones }, { "Mods/c/shapes.ini", shapes } });
    for (int i = 0; i < 3; ++i) Frame(gpu);
    REQUIRE(Mira::Match::filter.watching());

    const auto* const list = reinterpret_cast<command_list*>(&failures);
    const DrawArgs args{ const_cast<command_list*>(list), nullptr, kPlain[0], 1, 0, 0, 0, 0,
        g_command_lists.Rt(list) };
    const auto is = [&](const Mesh& mesh, uint32_t hash) { // as the claim asks
        mesh.Bind(list);
        DrawMesh m;
        return m.Is(args, hash, First(mesh.cut, kParts));
    };
    double worst = 0, step = 0;
    const auto frames_until = [&](auto&& draw, auto&& done) {
        for (int i = 0; i < 400; ++i) {
            if (done()) return i;
            draw();
            step = (std::max)(step, Frame(gpu));
        }
        return -1;
    };

    // Its vertices are hashed, its index buffer is read and then its bones, a step per frame.
    IbHash::Init(gpu.device.Get());
    const int took = frames_until(
        [&] {
            const auto t0 = std::chrono::steady_clock::now();
            Draw(told);
            worst = (std::max)(worst,
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        },
        [&] { return MiraDx12::IniHash(told.hash) == old.hash; });
    printf("  found after %d frames, at most %.3f ms of a drawing thread and %.3f ms of the one that presents\n", took, worst,
        step);
    CHECK(took >= 0 && took < 40);
    CHECK(MiraPort::Follows(old.hash, L"fits") && !MiraPort::Follows(old.hash, L"bones"));
    CHECK(is(told, old.hash) && !is(told, shaped_old.hash));
    CHECK(Sections(old.hash, 1) == 1 && Ran(L"fits") == 1 && Ran(L"bones") == 0);
    {
        auto info = PortApi::ModDraw{ true, kPlain[2], First(kPlain, 2), 0, 1, 0, true }.Info();
        CHECK(PortApi::RunSectionByName(Section(L"fits", L"component2").c_str(), &info));
        CHECK(!PortApi::RunSectionByName(Section(L"bones", L"component2").c_str(), &info)); // also by its name
        PortApi::RunPendingPost();
        CHECK(Ran(L"fits") == 2 && Ran(L"bones") == 0);
    }
    Client tool;
    REQUIRE(tool.Open());
    const auto matches = [&](const char* row) { return Has(Ask(gpu, tool, "matches"), row); };
    CHECK(matches(R"("path":"Mods\\a\\fits.ini","meshes":4,"meshHits":2,"remapped":4,"suspected":0,)"));
    CHECK(matches(R"("path":"Mods\\b\\bones.ini","meshes":4,"meshHits":0,"remapped":0,"suspected":4,)"
                  R"("textures":0,"textureHits":0,"doubt":"bones")"));

    // The script for the one with shape keys waits until the game's shape key loader ran with the same layout.
    CHECK(frames_until([&] { Draw(shaped); }, [&] { return MiraDx12::IniHash(shaped.hash) == shaped_old.hash; }) < 0);
    Sections(kShapeBuffer, 0); // the buffer is in the game
    CHECK(frames_until(
              [&] {
                  Draw(shaped);
                  Shapes(gpu, list, kShapeBuffer, 1234);
              },
              [&] { return MiraDx12::IniHash(shaped.hash) == shaped_old.hash; }) >= 0);

    // A texture of the game that a section names, recognised by the add-on.
    for (int i = 0; i < 3; ++i) MiraPort::NoteHash(0x55556666);
    Frame(gpu);
    CHECK(matches(R"("path":"Mods\\c\\shapes.ini","meshes":4,"meshHits":0,"remapped":4,"suspected":0,)"
                  R"("textures":2,"textureHits":2,)"));

    // Kept for the next start, and for a reload.
    PortApi::RequestReload();
    for (int i = 0; i < 3; ++i) Frame(gpu);
    CHECK(MiraDx12::IniHash(told.hash) == old.hash && std::filesystem::exists(root / "mira-remap.txt"));

    // A tool has all of it forgotten. The scripts' sections are nobody's until their mesh is found anew.
    const auto goes_by = [&](const Mesh& mesh, uint32_t hash) { return MiraDx12::IniHash(mesh.hash) == hash; };
    CHECK(Has(Ask(gpu, tool, "matches forget"), R"("undone":2)"));
    CHECK(goes_by(told, told.hash) && goes_by(shaped, shaped.hash) && MiraPort::Follows(old.hash, L"bones"));
    CHECK(!is(told, old.hash) && !std::filesystem::exists(root / "mira-remap.txt"));
    CHECK(frames_until([&] { Draw(told); }, [&] { return goes_by(told, old.hash); }) >= 0);
    CHECK(!MiraPort::Follows(old.hash, L"bones"));
    // The file is written by another thread.
    CHECK(frames_until([] { Sleep(1); }, [&] { return std::filesystem::exists(root / "mira-remap.txt"); }) >= 0);
    // So it is at any step of the reads that are under way, while the game records on other threads.
    {
        std::atomic<bool> stop{ false };
        std::atomic<int> drawn{ 0 };
        std::vector<std::thread> recorders;
        static const int s_lists[3] = {};
        for (const int& list_of : s_lists)
            recorders.emplace_back([&] {
                DrawArgs own = args;
                own.cmd_list = (command_list*)&list_of;
                while (!stop) {
                    Draw(told, &list_of);
                    DrawMesh m;
                    m.Is(own, old.hash, First(told.cut, kParts));
                    ++drawn;
                }
            });
        for (int i = 0; i < 40; ++i) {
            CHECK(Has(Ask(gpu, tool, "matches forget"), R"("undone":)"));
            for (int k = 0; k < i % 8; ++k) Frame(gpu);
        }
        const int found = frames_until([] { Sleep(1); }, [&] { return goes_by(told, old.hash); });
        stop = true;
        for (auto& r : recorders) r.join();
        printf("  found again after %d frames, %d times drawn while it was forgotten 40 times\n", found, drawn.load());
        CHECK(found >= 0);
    }
    // Its settings, without the scripts: what was found is not used for a while.
    std::ofstream(root / "mira-match.ini") << "remap = 0\n";
    CHECK(Has(Ask(gpu, tool, "settings match"), R"("read":["match"])") && goes_by(told, told.hash));
    std::ofstream(root / "mira-match.ini") << "remap = 1\n\n";
    CHECK(Has(Ask(gpu, tool, "settings match"), R"("read":["match"])") && goes_by(told, old.hash));

    // The scripts' own mesh is in the game after all.
    CHECK(frames_until([&] { Draw(old); }, [&] { return MiraDx12::IniHash(told.hash) == told.hash; }) >= 0);
    CHECK(Sections(old.hash, 1) == 2);
    // Its bones are counted to see whether the scripts' numbers hold at all: one of its two has the right ones.
    frames_until([&] { Draw(old); }, [&] { return Ask(gpu, tool, "matches").find(R"("compared":1)") != std::string::npos; });
    CHECK(matches(R"("bones":{"agree":1,"compared":1,"usable":true})"));

    // A mesh that does not tell its vertices: they are counted in the index buffer once every part was drawn.
    {
        Mira::Match::Filter& f = Mira::Match::filter;
        printf("  %u hash(es) still looked for\n", f.waiting.load());
    }
    std::filesystem::remove(root / "mira-remap.txt");
    std::string alone = "namespace = alone\n";
    for (uint32_t i = 0; i < kParts; ++i) alone += Part("fits", 0x0BADF00D, kPlain, i, kBones[i]);
    std::ofstream(root / "Mods/a/fits.ini", std::ios::binary) << alone;
    std::filesystem::remove_all(root / "Mods/b");
    std::filesystem::remove_all(root / "Mods/c");
    PortApi::RequestReload();
    for (int i = 0; i < 3; ++i) Frame(gpu);
    step = 0;
    int drawn = 0;
    const int counted = frames_until(
        [&] {
            // The game writes over its bones while they are on their way: they are asked for again, once the mesh
            // is looked at again.
            if (++drawn > 32 && drawn < 42) MiraDx12::ForgetMeshes(untold.stream[2], 4096);
            Draw(untold);
        },
        [&] { return MiraDx12::IniHash(untold.hash) == 0x0BADF00D; });
    printf("  without a told vertex count, and disturbed, after %d frames, at most %.3f ms of the thread that presents\n",
        counted, step);
    CHECK(counted >= 42);

    // What a draw that nobody cares about costs.
    MiraDx12::BeforeDrawIndexed(const_cast<command_list*>(list), 77, 5, 0);
    constexpr int kDraws = 2'000'000;
    for (const bool watching : { true, false }) {
        const uint32_t was = MiraDx12::g_watch.load();
        if (!watching) MiraDx12::g_watch.store(0);
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < kDraws; ++i)
            MiraDx12::BeforeDrawIndexed(const_cast<command_list*>(list), 300 + (i & 1023) * 3, i & 65535, 0);
        const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count();
        printf("  %.2f ns for a draw while meshes are %slooked for\n", ns / kDraws, watching ? "" : "not ");
        MiraDx12::g_watch.store(was);
    }

    // Its memory is given to something else while it is known.
    MiraDx12::ForgetMeshes(untold.stream[0], 256);
    Frame(gpu);
    MiraDx12::Shutdown();
}
