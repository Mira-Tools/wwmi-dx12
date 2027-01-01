// Which game mesh a draw is, told to the rules that find the meshes of scripts again after a game update
// (Mira/MatchRules.h). They go by the hash Direct3D 11 would give the mesh, over all of its vertices. D3D12 draws
// from addresses in big buffers, so how many vertices there are has to be found out first: from the shape key stream
// that is bound along, or from every index the mesh's draws use, if as many vertices fill the room up to the next
// stream. A mesh of which it stays unknown is left alone.
#include "mira_parts.h"
#include "mesh_reader.h"
#include "../addon/addon.h"
#include "../core/frame_clock.h"
#include "../core/log.h"
#include "../draw/draw_parts.h"
#include "../hooks/command_list_registry.h"
#include "../hooks/pipeline_registry.h"
#include "../mods/game_cb_reader.h"
#include "../mods/ib_hash.h"
#include "../mods/layout_registry.h"
#include "../shapekeys/shapekey_chain.h"
#include <map>
#include <mutex>

uint32_t ToldVertexCount(const CmdState& st); // draw_claim.cpp

namespace MiraDx12 {

using MiraPort::Segment;

std::atomic<uint64_t> g_open_meshes{ 0 };

namespace {
struct Mesh {
    MeshReader::Indices indices;
    uint32_t stride = 0;
    uint64_t next_stream = 0; // where the second vertex stream begins
    uint32_t reach = 0; // how far into the index buffer its draws went
    uint32_t grown = 0; // the frame they went further
    uint32_t drawn = 0;
    uint32_t vertices = 0; // 0 = not known yet
    uint32_t read = 0; // the reach that was read, or is being
    bool open = false; // every draw of it is looked at, for its reach
};
constexpr size_t kMostMeshes = 256;
constexpr uint32_t kSettled = 30; // frames in which no draw went further
constexpr uint32_t kPatience = 1800;

std::mutex g_mutex; // guards these
std::map<uint64_t, Mesh> g_meshes; // by the address of the first vertex stream
std::map<uint32_t, std::vector<Segment>> g_lost; // meshes whose bones are to be read again, by hash
std::atomic<bool> g_any{ false }; // of either, or a copy under way
MeshReader g_reader;
unsigned g_start = 0; // MiraPort::MatchStarts(), for the thread that steps

// As draw_claim.cpp's ToldVertexCount: streams lie one after the other, each from a 256-byte boundary.
bool Fits(uint64_t vb, const Mesh& m, uint32_t vertices)
{
    return vertices && m.next_stream == vb + (((uint64_t)vertices * m.stride + 255) & ~255ull);
}

uint64_t OpenBit(uint64_t vb)
{
    return 1ull << (vb * 0x9E3779B97F4A7C15ull >> 58);
}

void Close(Mesh& m)
{
    if (!m.open) return;
    m.open = false;
    uint64_t open = 0;
    for (const auto& [vb, mesh] : g_meshes)
        if (mesh.open) open |= OpenBit(vb);
    g_open_meshes.store(open, std::memory_order_relaxed);
}

void OnReach(uint64_t vb, uint32_t reach, uint32_t vertices)
{
    std::lock_guard l(g_mutex);
    const auto i = g_meshes.find(vb);
    if (i == g_meshes.end() || i->second.read != reach) return;
    Mesh& m = i->second;
    if (!vertices) m.read = 0;
    if (m.vertices || !Fits(vb, m, vertices)) return;
    m.vertices = vertices;
    Close(m);
}

void OnBones(unsigned start, uint32_t hash, std::span<const uint32_t> counts, bool lost)
{
    if (lost || start != g_start) return; // g_lost has it, for the mesh's next draw
    {
        std::lock_guard l(g_mutex);
        g_lost.erase(hash);
    }
    MiraPort::Bones(start, hash, counts);
}

// Its vertices, or 0 while they are not known. Under g_mutex.
uint32_t VerticesOf(uint64_t vb, Mesh& m, const CmdState& st, Segment s)
{
    m.drawn = g_frame_id;
    if (s.end() > m.reach) {
        m.reach = (uint32_t)s.end();
        m.grown = g_frame_id;
    }
    if (!m.vertices) m.vertices = ToldVertexCount(st);
    if (m.vertices) {
        Close(m);
        return m.vertices;
    }
    if (!m.open && m.read != m.reach) {
        m.open = true;
        g_open_meshes.fetch_or(OpenBit(vb), std::memory_order_relaxed);
    }
    if (m.open && m.read != m.reach && g_frame_id - m.grown >= kSettled) {
        m.read = m.reach;
        g_any.store(true, std::memory_order_relaxed);
        g_reader.Reach(vb, m.indices, m.reach);
    }
    return 0;
}

void ReadBones(unsigned start, uint32_t hash, const CmdState& st, const MeshReader::Indices& ib,
    std::vector<Segment> segments, int32_t base_vertex)
{
    const std::vector<MiraPort::BlendIndices> blend = MiraPort::BlendOf(st.gfx_pso);
    const VertexBind* const b = blend.empty() || blend.front().slot >= 16 ? nullptr : &st.vb[blend.front().slot];
    if (!b || !b->res || !b->va || !b->stride) {
        MiraPort::Bones(start, hash, {});
        return;
    }
    {
        std::lock_guard l(g_mutex);
        g_lost[hash] = segments;
        g_any.store(true, std::memory_order_relaxed);
    }
    g_reader.Bones(start, hash, ib, { b->res, b->va, b->stride }, blend, std::move(segments), base_vertex);
}
} // namespace

void NoteMeshDraw(reshade::api::command_list* cmd_list, uint32_t index_count, uint32_t first_index, int32_t base_vertex)
{
    const CmdState& st = g_command_lists.Gfx(cmd_list);
    const uint64_t vb = st.vb[0].va;
    const Segment segment{ first_index, index_count };
    const void* const buffer = reinterpret_cast<const void*>(vb);
    if (!vb || !st.ib.va || !st.vb[0].stride) return;
    const unsigned start = MiraPort::MatchStarts();
    const bool wanted = MiraPort::Wanted(segment, buffer);
    if (!wanted && !(g_open_meshes.load(std::memory_order_relaxed) & OpenBit(vb))) return;
    if (!st.ib.res || !st.vb[0].res) return;
    MeshReader::Indices ib{ st.ib.res, st.ib.va, st.ib.index_bytes ? st.ib.index_bytes : 2u };
    uint32_t vertices = 0;
    uint32_t reach = 0;
    {
        std::lock_guard l(g_mutex);
        auto i = g_meshes.find(vb);
        if (!wanted && (i == g_meshes.end() || !i->second.open)) return;
        if (i == g_meshes.end()) {
            if (g_meshes.size() >= kMostMeshes) return;
            i = g_meshes.try_emplace(vb).first;
            i->second.grown = g_frame_id;
            g_any.store(true, std::memory_order_relaxed);
        }
        Mesh& m = i->second;
        m.indices = ib;
        m.stride = st.vb[0].stride;
        m.next_stream = st.vb[1].va;
        vertices = VerticesOf(vb, m, st, segment);
        reach = m.reach;
    }
    if (!vertices || !wanted) return;
    const uint32_t hash =
        IbHash::Lookup(ib.res, (uint32_t)(ib.va - ib.res->GetGPUVirtualAddress()), reach * ib.bytes, ib.bytes,
            st.vb[0].res, (uint32_t)(vb - st.vb[0].res->GetGPUVirtualAddress()), st.vb[0].stride, false, vertices);
    if (!hash) return; // on its way
    const uint64_t left = ib.res->GetDesc().Width - (ib.va - ib.res->GetGPUVirtualAddress());
    std::vector<Segment> segments = MiraPort::Drawn(hash, segment, buffer, left / ib.bytes);
    if (segments.empty() && g_any.load(std::memory_order_relaxed) && !g_reader.Busy()) {
        std::lock_guard l(g_mutex);
        if (const auto lost = g_lost.find(hash); lost != g_lost.end()) segments = lost->second;
    }
    if (!segments.empty()) ReadBones(start, hash, st, ib, std::move(segments), base_vertex);
}

void NoteShapeKeys(reshade::api::command_list* cmd_list, const SkU0Ident& u0)
{
    if (!u0.shapekey || !MiraPort::WantsShapes(u0.desc)) return;
    const int root = g_layouts.CsCb0Root(g_command_lists.CmpLayout(cmd_list));
    if (root < 0 || root >= 64) return;
    const RootCbvBind& cb = g_command_lists.Cbv(cmd_list).binds[root];
    uint32_t rows[MiraPort::kShapeRows][4];
    // The game wrote them for this dispatch before it recorded it, into memory the processor sees.
    if (g_game_cbs.Snapshot(cb.res, cb.va, reinterpret_cast<uint8_t*>(rows), sizeof rows) == sizeof rows)
        MiraPort::Shapes(u0.desc, rows);
}

void ForgetMeshes(uint64_t va, uint64_t bytes)
{
    if (!g_any.load(std::memory_order_relaxed) || !va || !bytes) return;
    g_reader.Forget(va, bytes);
    std::lock_guard l(g_mutex);
    const auto first = g_meshes.lower_bound(va);
    const auto last = g_meshes.lower_bound(va + bytes);
    for (auto i = first; i != last; ++i) Close(i->second);
    g_meshes.erase(first, last);
}

void MatchStep()
{
    if (!g_any.load(std::memory_order_relaxed)) return;
    if (!g_reader.on_reach) {
        g_reader.on_reach = OnReach;
        g_reader.on_bones = OnBones;
    }
    if (const unsigned start = MiraPort::MatchStarts(); start != g_start) {
        g_start = start;
        g_reader.DropBones();
        std::lock_guard l(g_mutex);
        g_lost.clear();
    }
    g_reader.Poll();
    if (g_frame_id % 256u) return;
    std::lock_guard l(g_mutex);
    for (auto i = g_meshes.begin(); i != g_meshes.end();) {
        Mesh& m = i->second;
        if (m.open && g_frame_id - m.grown > kPatience) {
            Close(m);
            m.read = m.reach; // unless a draw goes further
            logger::write("MATCH: a mesh of %u indices or more does not tell how many vertices it has -- it is not "
                          "looked for under another hash",
                m.reach);
        }
        if (g_frame_id - m.drawn > kPatience) {
            Close(m);
            i = g_meshes.erase(i);
        } else {
            ++i;
        }
    }
    if (g_meshes.empty() && g_lost.empty() && !g_reader.Busy()) g_any.store(false, std::memory_order_relaxed);
}

void RecordReads(ID3D12GraphicsCommandList* cl)
{
    g_reader.Record(g_addon.d3d12_device, cl);
    StageRecordReads(cl);
}

void ReadsSubmitted(ID3D12Fence* fence, uint64_t value)
{
    g_reader.Submitted(fence, value);
    StageReadsSubmitted(fence, value);
}

void ReadsDropped()
{
    g_reader.NotSubmitted();
    StageReadsDropped();
}

} // namespace MiraDx12
