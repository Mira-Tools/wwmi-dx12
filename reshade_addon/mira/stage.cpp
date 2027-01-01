// Characters that dance to motions (Mira/Stage.h, the engine's qaqr/docs/motion.md) on Direct3D 12.
//
// The game fills its bone tables in upload heaps, where nobody is told of it, and records on several threads. So a
// table is known by its address and looked at where a draw is about to be recorded with it. The first draw that shows
// it in a frame has it decided, under a lock, what stands in its place; every other pass finds that without one.
// The choice is bound as if the game had: the Mods, the scripts and the game's own draw all read it.
#include "mira_parts.h"
#include "stage_face.h"
#include "stage_mesh.h"
#include "stage_tables.h"
#include "engine/stage_port.h"
#include "../addon/addon.h"
#include "../core/handle_table.h"
#include "../core/log.h"
#include "../hooks/command_list_registry.h"
#include "../hooks/descriptor_shadow.h"
#include "../hooks/resource_tracker.h"
#include "../hooks/pipeline_registry.h"
#include "../mods/game_cb_reader.h"
#include "../mods/layout_registry.h"
#include "../shapekeys/shapekey_chain.h"
#include "Mira/Camera.h"
#include "Mira/SettingsFiles.h"
#include "Mira/Stage.h"
#include "Mira/StageHost.h"
#include "Mira/motion/library.h"
#include "Mira/stage/director.h"
#include "Mira/stage/faces.h"
#include <chrono>
#include <filesystem>
#include <immintrin.h>
#include <mutex>

namespace MiraDx12 {

using namespace reshade::api;
namespace stage = mira::stage;
using Clock = std::chrono::steady_clock;

namespace {
constexpr uint32_t kBones = (uint32_t)stage::tableBones;
constexpr uint32_t kRowBytes = kBoneStride;
enum Place : uint8_t { kPrev, kNow, kFace }; // of CmdBlock::stage

// What a pipeline's vertices hang on, from its first draw.
struct Skin {
    static constexpr uint32_t kNone = 0xFF;
    uint8_t param[2] = { kNone, kNone }; // the root parameters of vs-cb3 and vs-cb4, where they hold bones
    uint8_t object = kNone; // and of vs-cb2
    uint8_t known = 0;
    bool Any() const { return object != kNone && (param[kPrev] != kNone || param[kNow] != kNone); }
};
struct SkinRecord {
    std::atomic<Skin> skin{};
};
static_assert(sizeof(Skin) == 4);

// A table that was read ahead of the lock, by the thread that wants it.
struct Ahead {
    uint64_t va = 0;
    uint32_t frame = 0;
    uint32_t bones = 0;
    float rows[stage::tableFloats];
};

// Held for some microseconds at a time, which is less than it takes to put a thread to sleep and wake it again.
class Lock {
public:
    void lock()
    {
        for (int i = 0; i < 1000; ++i) {
            if (mutex_.try_lock()) return;
            _mm_pause();
        }
        mutex_.lock();
    }
    void unlock() { mutex_.unlock(); }

private:
    std::mutex mutex_;
};

struct Host {
    // Guards everything below but what is atomic. No thread that records holds it for longer than a character takes.
    Lock lock;
    std::unique_ptr<stage::Director> director;
    stage::Faces faces;
    StageTables tables;
    StageChoices choices;
    StageMesh mesh;
    StageFace face;
    RootCbvBind drawn[2]; // the tables of the draw at hand, and what was read of one before the lock was taken
    const Ahead* ahead = nullptr;
    uint64_t face_ids = 0;
    bool failed = false;
    Clock::time_point stepped;
    StageCost cost;

    HandleTable<SkinRecord> skins;
    std::atomic<uint32_t> frame{ 1 };
    std::atomic<bool> on{ false };
    bool watched = false; // the draws of the frame that ends were looked at
    std::atomic<bool> faces_on{ false };
    std::atomic<bool> fetching{ false };
    // By section: how many bones of its table were needed, and in which frame. They are needed again in the next one.
    std::atomic<uint64_t> wanted[1024]{};
};
Host* g_host = nullptr; // made by the first step, on the thread that steps

int64_t Ticks()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}
double Microseconds(int64_t ticks)
{
    static const double s_us = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return 1e6 / (double)f.QuadPart;
    }();
    return (double)ticks * s_us;
}

uint64_t Mix(uint64_t h, uint64_t v)
{
    h = (h ^ v) * 0x9E3779B97F4A7C15ull;
    return h ^ (h >> 29);
}

// The first bones may be hidden, which the game does by shrinking them to nothing.
bool HoldsBones(const float* rows, uint32_t bones)
{
    for (uint32_t i = 0; i < (std::min)(bones, 16u); ++i)
        if (LooksLikeBone(rows + i * 12)) return true;
    return false;
}

Skin Learn(SkinRecord& record, uint64_t pso, uint64_t layout)
{
    Skin s;
    s.known = 1;
    int now = -1, prev = -1;
    if (g_pipelines.Skinned(pso)) g_layouts.BoneRoots(layout, &now, &prev);
    const auto bones = [&](int param, uint32_t reg) {
        uint32_t bytes = 0;
        if (param < 0 || param >= 64) return false;
        if (g_pipelines.VsCbufferBytes(pso, reg, bytes)) return bytes == kBoneCBBytes;
        s.known = 0; // its declarations may still be read. Until then both may hold bones
        return true;
    };
    if (bones(prev, 3)) s.param[kPrev] = (uint8_t)prev;
    if (bones(now, 4)) s.param[kNow] = (uint8_t)now;
    if (const int object = g_layouts.ObjectCbRoot(layout); object >= 0 && object < 64) s.object = (uint8_t)object;
    record.skin.store(s, std::memory_order_relaxed);
    return s;
}

// What the game has bound at a root parameter: what it wrote down last, unless a table of ours stands there.
const RootCbvBind* Bound(const CmdBlock& b, const CmdRootArgs& root, const CmdStandIn& in, uint32_t param)
{
    if (root.kind[param] != CmdRootArgs::kCbv || !root.value[param]) return nullptr;
    if (in.ours && root.value[param] == in.ours) return &in.game;
    const RootCbvBind& at = b.cbv.binds[param];
    return at.res && at.va == root.value[param] ? &at : nullptr;
}

void Stand(command_list* cmd_list, CmdStandIn& in, uint32_t param, const RootCbvBind& game, const RootCbvBind& ours,
    bool compute = false)
{
    const CmdRootArgs& root = compute ? *g_command_lists.CmpRoot(cmd_list) : g_command_lists.GfxRoot(cmd_list);
    const bool standing = in.ours && root.value[param] == in.ours;
    if (!ours.va) {
        if (standing) BindRootCbv(cmd_list, param, RootCbvBind(in.game), compute);
        in.ours = 0;
        return;
    }
    if (standing && in.ours == ours.va) return;
    in.game = RootCbvBind(game);
    in.ours = ours.va;
    BindRootCbv(cmd_list, param, ours, compute);
}

struct Section {
    uint32_t count, first;
    int32_t base;
};

// Under the lock.
StageChoice Ask(Host& h, const CmdState& st, const Section& s, const RootCbvBind* const (&bones)[2], const float* world,
    std::atomic<uint64_t>& wanted, uint32_t frame)
{
    StageChoice out;
    stage::Cast& cast = h.director->cast();
    const auto id = [](uint64_t va) { return reinterpret_cast<const void*>(va); };
    stage::Draw d;
    d.vertices = id(st.vb[0].va);
    d.indices = id(st.ib.va);
    d.range = { s.first, s.count, s.base };
    for (int i = 0; i < 2; ++i) {
        h.drawn[i] = bones[i] ? *bones[i] : RootCbvBind();
        d.slots[i] = id(h.drawn[i].va);
    }
    d.world = world;
    stage::Answer a;
    const bool swapped = cast.draw(d, a);
    if (a.looked) wanted.store((uint64_t)frame << 32 | a.looked, std::memory_order_relaxed);
    if (a.fetch) {
        if (!h.mesh.Ask(a.fetch, st, MiraPort::StageVerticesOf(st.gfx_pso), cast.wanted(a.fetch)))
            cast.geometry(a.fetch, []() -> mira::rig::Mesh { throw std::runtime_error("its vertices cannot be read back"); });
        h.fetching.store(h.mesh.Busy() || h.face.Busy(), std::memory_order_relaxed);
    }
    if (!swapped || !a.actor) return out;
    for (int i = 0; i < 2; ++i) {
        if (!a.slots[i].id || !bones[i]) continue;
        const RootCbvBind* const put = h.tables.Put(
            g_addon.d3d12_device, a.slots[i].id, a.slots[i].rows, a.slots[i].bones * kRowBytes, frame, &h.cost.written);
        if (!put) {
            h.failed = true;
            return {};
        }
        out.to[i] = *put;
    }
    // The results of the shape keys are read as vertices.
    if (h.faces.watching() && (frame & 15) == 0)
        for (const VertexBind& vb : st.vb) {
            if (!vb.res) continue;
            h.faces.drawn(*h.director, a.actor, vb.res);
            if (!h.face.Seeks(vb.res)) continue;
            const Mira::StageVertices form = MiraPort::StageVerticesOf(st.gfx_pso);
            if (const auto rig = cast.shape(a.actor); rig && form.usable && form.positionSlot < std::size(st.vb))
                h.face.Shown(vb.res, st.vb[form.positionSlot], form.positionOffset, *rig);
        }
    return out;
}

const StageChoice* Decide(Host& h, const CmdBlock& b, const Skin& skin, const Section& s,
    const RootCbvBind* const (&bones)[2], uint64_t key, uint32_t frame)
{
    const int64_t t0 = Ticks();
    const CmdStandIn none;
    const RootCbvBind* const object = Bound(b, b.gfx_root, none, skin.object);
    alignas(16) float world[16];
    if (!object || g_game_cbs.Snapshot(object->res, object->va, reinterpret_cast<uint8_t*>(world), sizeof world) != sizeof world) {
        std::lock_guard l(h.lock);
        return h.choices.Add(key, {}, frame); // nothing tells where it stands
    }
    // Reading a table takes longer than everything else here, so it is not done while others wait.
    static thread_local std::unique_ptr<Ahead> t_ahead;
    std::atomic<uint64_t>& wanted = h.wanted[Mix(b.gfx.ib.va, s.first) >> 54];
    const uint64_t last = wanted.load(std::memory_order_relaxed);
    const RootCbvBind& current = *(bones[kNow] ? bones[kNow] : bones[kPrev]);
    if (last >> 32 && (last >> 32) + 1 >= frame) {
        if (!t_ahead) t_ahead = std::make_unique<Ahead>();
        const uint32_t count = (uint32_t)last;
        t_ahead->va = current.va;
        t_ahead->frame = frame;
        t_ahead->bones = g_game_cbs.Snapshot(current.res, current.va, reinterpret_cast<uint8_t*>(t_ahead->rows),
                             count * kRowBytes) / kRowBytes;
    }
    const int64_t t1 = Ticks();
    std::lock_guard l(h.lock);
    const int64_t t2 = Ticks();
    const StageChoice* out = h.choices.Find(key); // another thread may have been faster
    if (!out && h.on.load(std::memory_order_relaxed)) {
        h.ahead = t_ahead && t_ahead->va == current.va && t_ahead->frame == frame ? t_ahead.get() : nullptr;
        out = h.choices.Add(key, Ask(h, b.gfx, s, bones, world, wanted, frame), frame);
        h.ahead = nullptr;
    }
    StageCost& c = h.cost;
    const double us = Microseconds(Ticks() - t0), waited = Microseconds(t2 - t1);
    ++c.looks;
    c.us += us;
    c.waited += waited;
    c.longest = (std::max)(c.longest, us);
    return out;
}

// The contents of a table at hand, for the cast.
bool Load(Host& h, const void* id, float* rows, uint32_t bones)
{
    const uint64_t va = reinterpret_cast<uint64_t>(id);
    uint32_t have = 0;
    if (h.ahead && h.ahead->va == va && h.ahead->bones >= bones) {
        memcpy(rows, h.ahead->rows, (size_t)bones * kRowBytes);
        have = h.ahead->bones;
    } else {
        const RootCbvBind& at = h.drawn[va == h.drawn[kNow].va ? kNow : kPrev];
        have = g_game_cbs.Snapshot(at.res, at.va, reinterpret_cast<uint8_t*>(rows), bones * kRowBytes) / kRowBytes;
    }
    ++h.cost.tables;
    h.cost.bytes += (uint64_t)have * kRowBytes;
    return have >= bones && HoldsBones(rows, bones);
}

void Log(const std::string& line)
{
    logger::write("%s", line.c_str());
}

void LogCost(Host& h)
{
    static uint32_t s_frames = 0;
    if (++s_frames < 600) return;
    const StageCost c = std::exchange(h.cost, {});
    if (c.written)
        logger::write("STAGE: %u frames: %.1f draws looked at and %.1f tables read (%.1f KB) a frame, %.1f bound in "
                      "place of the game's, in %.0f us on all threads that record, %.1f us of them waiting; the longest "
                      "draw took %.0f us",
            s_frames, (double)c.looks / s_frames, (double)c.tables / s_frames, (double)c.bytes / 1024 / s_frames,
            (double)c.written / s_frames, c.us / s_frames, c.waited / s_frames, c.longest);
    s_frames = 0;
}
} // namespace

void StageDraw(command_list* cmd_list, uint32_t index_count, uint32_t first_index, int32_t base_vertex)
{
    Host* const h = g_host;
    CmdBlock* const b = g_command_lists.Block(cmd_list);
    if (!h || !b || !index_count || g_addon.faulted) return;
    SkinRecord* const record = h->skins.Get(b->gfx.gfx_pso);
    if (!record || !b->gfx_root.layout) return;
    Skin skin = record->skin.load(std::memory_order_relaxed);
    if (!skin.known) skin = Learn(*record, b->gfx.gfx_pso, b->gfx_root.layout);
    if (!skin.Any()) return;
    const RootCbvBind* bones[2]{};
    for (int i = 0; i < 2; ++i)
        if (skin.param[i] != Skin::kNone) bones[i] = Bound(*b, b->gfx_root, b->stage[i], skin.param[i]);
    if (!bones[kNow] && (skin.param[kNow] != Skin::kNone || !bones[kPrev])) return;
    const uint32_t frame = h->frame.load(std::memory_order_acquire);
    uint64_t key = Mix(frame, bones[kNow] ? bones[kNow]->va : 0);
    key = Mix(key, bones[kPrev] ? bones[kPrev]->va : 0);
    key = Mix(key, b->gfx.ib.va);
    key = Mix(key, (uint64_t)index_count << 32 | first_index);
    key = Mix(key, (uint32_t)base_vertex) | 1;
    const StageChoice* choice = h->choices.Find(key);
    if (!choice) choice = Decide(*h, *b, skin, { index_count, first_index, base_vertex }, bones, key, frame);
    if (!choice) return;
    for (int i = 0; i < 2; ++i)
        if (bones[i]) Stand(cmd_list, b->stage[i], skin.param[i], *bones[i], choice->to[i]);
}

RootCbvBind StageBehind(command_list* cmd_list, const RootCbvBind& bound)
{
    if (const CmdBlock* const b = g_host ? g_command_lists.Block(cmd_list) : nullptr)
        for (const Place i : { kPrev, kNow })
            if (b->stage[i].ours && b->stage[i].ours == bound.va) return b->stage[i].game;
    return bound;
}

void StageForget(pipeline pipeline)
{
    if (!g_host) return;
    if (SkinRecord* const record = g_host->skins.Find(pipeline.handle)) record->skin.store(Skin{}, std::memory_order_relaxed);
}

// What the shader of the shape keys reads at a texture register, which the game binds a typed view of a buffer to.
StageFace::Keys KeysAt(command_list* cmd_list, uint32_t reg, bool moves)
{
    RegBind at;
    g_layouts.WithRegMap(g_command_lists.CmpLayout(cmd_list), [&](const LayoutRegMap& m) { at = m.t_cs[reg]; });
    if (at.param >= 64 || !at.is_table) return {};
    const descriptor_table table = g_command_lists.Gfx(cmd_list).root[at.param].compute_table();
    descriptor_heap heap{};
    uint32_t slot = 0;
    device* const dev = cmd_list->get_device();
    if (table.handle) dev->get_descriptor_heap_offset(table, at.offset, 0, &heap, &slot);
    ResInfo ri{};
    if (!heap.handle || !g_descriptors.Find({ heap.handle, slot }, ri) || !ri.res || !ri.view_handle ||
        !g_resources.ViewedLive(ri))
        return {};
    const resource_view_desc view = dev->get_resource_view_desc({ ri.view_handle });
    if (view.type != resource_view_type::buffer) return {};
    uint32_t size = 0;
    switch (view.format) {
    case format::r32_uint:
    case format::r32_sint: size = moves ? 0 : 4; break;
    case format::r16_uint: size = moves ? 0 : 2; break;
    case format::r16_float: size = moves ? 2 : 0; break;
    case format::r32_float: size = moves ? 4 : 0; break;
    default: break;
    }
    const uint64_t bytes = ri.res->GetDesc().Width;
    const uint64_t from = view.buffer.offset * size;
    if (!size || from >= bytes) return {};
    return { ri.res, ri.res->GetGPUVirtualAddress() + from,
        (std::min)(bytes - from, view.buffer.size > bytes ? bytes : view.buffer.size * size), size };
}

// The expressions of a motion go into the weights of the shape keys that the shader adds up. They stay bound: the next
// dispatch of it finds them, whether the game bound its next block or believes that its own is still there.
void StageShapeKeys(command_list* cmd_list, const SkU0Ident&)
{
    Host* const h = g_host;
    CmdBlock* const b = h && h->faces_on.load(std::memory_order_relaxed) ? g_command_lists.Block(cmd_list) : nullptr;
    const int param = b ? g_layouts.CsCb0Root(b->cmp_layout) : -1;
    if (param < 0 || param >= 64) return;
    const RootCbvBind* const at = Bound(*b, b->cmp_root, b->stage[kFace], (uint32_t)param);
    if (!at) return;
    const RootCbvBind game = *at;
    stage::FaceBlock block;
    ID3D12Resource* result = nullptr;
    unsigned size = 0;
    RootCbvBind ours;
    if (g_game_cbs.Snapshot(game.res, game.va, reinterpret_cast<uint8_t*>(&block), sizeof block) == sizeof block &&
        SkU0ResourceNow(cmd_list, &result, &size) && result) {
        std::lock_guard l(h->lock);
        if (h->on.load(std::memory_order_relaxed)) {
            const stage::FaceBlock given = block;
            if (h->faces.dispatch(*h->director, block, result))
                if (const RootCbvBind* const put = h->tables.Put(g_addon.d3d12_device, 1ull << 63 | ++h->face_ids,
                        &block, sizeof block, h->frame.load(std::memory_order_relaxed)))
                    ours = *put;
            if (const uint64_t face = h->faces.wanted()) {
                if (!h->face.Ask(face, given, result, KeysAt(cmd_list, 0, false), KeysAt(cmd_list, 1, true)))
                    h->faces.forget(face);
                h->fetching.store(h->mesh.Busy() || h->face.Busy(), std::memory_order_relaxed);
            }
        }
    }
    Stand(cmd_list, b->stage[kFace], (uint32_t)param, game, ours, true);
}

bool StageShapeKeysEnd(command_list*, bool, uint32_t, uint32_t, uint32_t)
{
    return false;
}

uint32_t StageStep()
{
    if (!g_host) {
        auto* const h = new Host;
        h->stepped = Clock::now();
        h->director = std::make_unique<stage::Director>(std::filesystem::path(g_addon.wwmi_dir),
            stage::make_soundtrack(), MiraPort::StageKey, Log);
        h->director->cast().load = [h](const void* id, float* rows, uint32_t bones) { return Load(*h, id, rows, bones); };
        g_host = h;
        Mira::StageReload();
    }
    Host& h = *g_host;
    // Also while the stage is switched off, when nothing below comes to StageLeads, which does the same.
    static bool s_posed = false;
    if (s_posed != Mira::Camera::HoldsPose()) h.director->hold(s_posed = !s_posed);
    const Clock::time_point now = Clock::now();
    const double seconds = std::chrono::duration<double>(now - h.stepped).count();
    h.stepped = now;
    const bool want = h.director->on() && !h.failed;
    const bool was = h.on.load(std::memory_order_relaxed);
    if (!want && !was) return 0;
    DWORD owner = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &owner);
    std::lock_guard l(h.lock);
    if (want && !was) h.faces.load(h.director->performances(), Log);
    if (!want && h.failed) logger::write("STAGE: there is no memory for its tables -- it is off until the game restarts");
    uint32_t mesh = 0;
    std::function<mira::rig::Mesh()> read;
    if (h.mesh.Poll(mesh, read)) h.director->cast().geometry(mesh, std::move(read));
    if (h.face.Busy())
        h.face.Poll([&](uint64_t face, auto shape) { h.faces.study(*h.director, face, std::move(shape)); },
            [&](uint64_t face) { h.faces.forget(face); });
    h.fetching.store(h.mesh.Busy() || h.face.Busy(), std::memory_order_relaxed);
    const uint32_t frame = h.frame.load(std::memory_order_relaxed) + 1;
    h.choices.Begin(frame);
    h.tables.Sweep(frame);
    h.director->tick(seconds, owner == GetCurrentProcessId(), h.watched);
    if (h.director->playing()) h.tables.Reserve(g_addon.d3d12_device, frame); // making memory takes a thread too long
    h.faces_on.store(want && h.faces.frame(*h.director), std::memory_order_relaxed);
    h.on.store(want, std::memory_order_relaxed);
    h.frame.store(frame, std::memory_order_release);
    LogCost(h);
    Mira::StageLeads(want);
    h.watched = want && (frame % 4 == 0 || !h.director->idle());
    return h.watched ? kWatchStage : 0;
}

void StageRecordReads(ID3D12GraphicsCommandList* cl)
{
    if (!g_host || !g_host->fetching.load(std::memory_order_relaxed)) return;
    std::lock_guard l(g_host->lock);
    g_host->mesh.Record(g_addon.d3d12_device, cl);
    g_host->face.Record(g_addon.d3d12_device, cl);
}

void StageReadsSubmitted(ID3D12Fence* fence, uint64_t value)
{
    if (!g_host || !g_host->fetching.load(std::memory_order_relaxed)) return;
    std::lock_guard l(g_host->lock);
    g_host->mesh.Submitted(fence, value);
    g_host->face.Submitted(fence, value);
}

void StageReadsDropped()
{
    if (!g_host || !g_host->fetching.load(std::memory_order_relaxed)) return;
    std::lock_guard l(g_host->lock);
    g_host->mesh.NotSubmitted();
    g_host->face.NotSubmitted();
}

void StageShutdown()
{
    if (!g_host) return;
    g_watch.fetch_and(~(uint32_t)kWatchStage, std::memory_order_relaxed);
    Mira::StageLeads(false);
    std::unique_ptr<stage::Director> gone;
    {
        std::lock_guard l(g_host->lock);
        g_host->on.store(false, std::memory_order_relaxed);
        g_host->faces_on.store(false, std::memory_order_relaxed);
        gone = std::move(g_host->director);
    }
    // Its thread ends with it. The rest stays for a draw that may still be looking.
}

StageCost TakeStageCost()
{
    if (!g_host) return {};
    std::lock_guard l(g_host->lock);
    return std::exchange(g_host->cost, {});
}

} // namespace MiraDx12

namespace Mira {

mira::stage::Director* Stage()
{
    return MiraDx12::g_host ? MiraDx12::g_host->director.get() : nullptr;
}

mira::stage::Reply StageCommand(std::span<const std::string> words)
{
    MiraDx12::Host* const h = MiraDx12::g_host;
    if (!h || !h->director) return { {}, "not_ready" };
    return mira::stage::Faces::mine(words) ? h->faces.command(words) : h->director->command(words);
}

void StageReload()
{
    MiraDx12::Host* const h = MiraDx12::g_host;
    if (!h || !h->director) return;
    std::lock_guard l(h->lock);
    h->director->reload();
    // Only now it is known which files there are.
    SettingsFiles::Outcome& outcome = SettingsFiles::Begin("stage");
    if (!h->director->settings().valid) {
        outcome.refuse("mira-stage.ini", "it is not understood");
        outcome.problems.back().line = h->director->settings().line;
    }
    if (h->on.load(std::memory_order_relaxed)) h->faces.load(h->director->performances(), MiraDx12::Log);
}

namespace {
// As stage_files() of the engine's StageD3D11.cpp: the settings, and what tells that a performance came, went or has
// other files.
std::vector<std::filesystem::path> StageFiles()
{
    namespace fs = std::filesystem;
    MiraDx12::Host* const h = MiraDx12::g_host;
    if (!h || !h->director) return {};
    std::vector<fs::path> out{ fs::path(g_addon.wwmi_dir) / "mira-stage.ini" };
    if (!h->director->on()) return out;
    const fs::path root = h->director->performances();
    out.push_back(root);
    out.push_back(root / "faces.ini");
    out.push_back(fs::path(g_addon.wwmi_dir) / "mira-faces.ini");
    std::error_code error;
    for (fs::directory_iterator it(root, error), end;
         !error && it != end && out.size() < 2 * mira::motion::maxSets; it.increment(error)) {
        if (!it->is_directory(error)) continue;
        out.push_back(it->path());
        out.push_back(it->path() / "set.ini");
    }
    return out;
}
const bool s_settings_known = SettingsFiles::Add("stage", StageFiles, StageReload);
} // namespace

} // namespace Mira
