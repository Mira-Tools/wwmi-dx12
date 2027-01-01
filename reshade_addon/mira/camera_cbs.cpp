// The View constants of the game on their way to the camera module (Mira/Camera.h). On Direct3D 12 the game writes
// constants straight into upload heaps and binds them by address, so they are changed in place where a draw or a
// dispatch is about to be recorded with them: after the game filled them, and before any list that reads them is
// executed. Reading that memory back is slow. What is looked at is narrowed by what the bound shaders declare: first
// the buffers as large as the View, and while the picture is another camera's also the small ones of pixel and compute
// shaders, until a shader has shown that it has nothing of the camera in them. Every address once a frame.
#include "mira_parts.h"
#include "../addon/addon.h"
#include "../core/dxil_cb.h"
#include "../core/frame_clock.h"
#include "../core/handle_table.h"
#include "../core/log.h"
#include "../hooks/command_list_registry.h"
#include "../hooks/pipeline_registry.h"
#include "../mods/game_cb_reader.h"
#include "../mods/layout_registry.h"
#include "Mira/Camera.h"
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>

namespace MiraDx12 {

using namespace reshade::api;
namespace Camera = Mira::Camera;

namespace {
constexpr uint32_t kSmallest = 64; // a matrix
constexpr uint32_t kSmall = 4096; // Mira/Camera.h: larger ones carry nothing worked out from the camera
constexpr uint32_t kView = 1024; // no View is smaller
constexpr uint32_t kOddViews = 4; // looks per frame at buffers of another size than the View was found to have
constexpr uint32_t kNewUses = 512; // looks per frame at buffers that have shown nothing so far
constexpr uint8_t kGiveUp = 12; // that many looks without a trace of the camera
constexpr uint8_t kCarries = 255;

// A constant buffer that a pipeline's shaders read through a root parameter.
struct Use {
    uint8_t param = 0;
    bool carrier = false; // worth a look for what it carries
    uint32_t bytes = 0;
    std::atomic<uint8_t> looks{ 0 }; // without finding anything; kCarries once it did
};
struct Uses {
    uint32_t count = 0;
    std::unique_ptr<Use[]> all;
};
struct Pipeline {
    std::atomic<const Uses*> uses{ nullptr };
};
HandleTable<Pipeline> g_uses;
std::mutex g_make; // guards what follows
std::vector<std::unique_ptr<const Uses>> g_made; // a draw may still read one whose pipeline is gone
std::unordered_map<uint64_t, CbSizes> g_compute; // what a compute pipeline declares, from its creation
std::atomic<bool> g_any_uses{ false };

// The addresses looked at in a frame.
class Visited {
public:
    bool First(uint64_t va, uint32_t frame)
    {
        std::atomic<uint64_t>* const slots = slots_.load(std::memory_order_acquire);
        if (!slots) return true;
        const uint64_t mark = ((va >> 4) << 20) | (frame & 0xFFFFF);
        const uint32_t at = (uint32_t)(((va >> 4) * 0x9E3779B97F4A7C15ull) >> (64 - kBits));
        for (uint32_t i = 0; i < 8; ++i) {
            std::atomic<uint64_t>& slot = slots[(at + i) & (kSlots - 1)];
            uint64_t held = slot.load(std::memory_order_relaxed);
            if (held == mark) return false;
            if ((held & 0xFFFFF) == (frame & 0xFFFFF)) continue;
            if (slot.compare_exchange_strong(held, mark)) return true;
            if (held == mark) return false;
        }
        return true; // handing it in twice does no harm
    }
    void Make()
    {
        if (!slots_.load(std::memory_order_relaxed)) slots_.store(new std::atomic<uint64_t>[kSlots]());
    }

private:
    static constexpr uint32_t kBits = 14;
    static constexpr uint32_t kSlots = 1u << kBits;
    std::atomic<std::atomic<uint64_t>*> slots_{ nullptr };
};
Visited g_visited;

// What a recording thread dealt with last at each root parameter: a pass binds its View for every draw.
struct Done {
    uint64_t va[64]{};
    uint32_t frame[64]{};
};
thread_local Done t_done;

struct Mapped {
    uint8_t* data = nullptr; // null: not in an upload heap
    uint64_t base = 0;
    uint64_t width = 0;
};
std::shared_mutex g_map_mutex;
std::unordered_map<ID3D12Resource*, Mapped> g_mapped; // under g_map_mutex
std::atomic<bool> g_any_mapped{ false };

std::atomic<uint32_t> g_view_bytes{ 0 }; // what shaders declare for the View, once one was written
std::atomic<uint32_t> g_view_frame{ 0 }; // the last frame that one was
std::atomic<uint32_t> g_odd_views{ 0 }; // of this frame
std::atomic<uint32_t> g_new_uses{ 0 };

std::atomic<uint32_t> g_views{ 0 };
std::atomic<uint32_t> g_carried{ 0 };
std::atomic<uint32_t> g_looks{ 0 };
std::atomic<uint64_t> g_bytes{ 0 };
std::atomic<uint64_t> g_ticks{ 0 };

uint8_t* At(ID3D12Resource* res, uint64_t va, uint32_t* bytes)
{
    Mapped m;
    bool known = false;
    {
        std::shared_lock l(g_map_mutex);
        if (const auto i = g_mapped.find(res); i != g_mapped.end()) {
            m = i->second;
            known = true;
        }
    }
    if (!known) {
        D3D12_HEAP_PROPERTIES heap{};
        D3D12_HEAP_FLAGS flags{};
        const D3D12_RANGE none{ 0, 0 };
        void* data = nullptr;
        if (SUCCEEDED(res->GetHeapProperties(&heap, &flags)) && heap.Type == D3D12_HEAP_TYPE_UPLOAD &&
            SUCCEEDED(res->Map(0, &none, &data)) && data)
            m = { static_cast<uint8_t*>(data), res->GetGPUVirtualAddress(), res->GetDesc().Width };
        std::unique_lock l(g_map_mutex);
        g_mapped.insert_or_assign(res, m);
        g_any_mapped.store(true, std::memory_order_relaxed);
    }
    if (!m.data || va < m.base || va - m.base >= m.width) return nullptr;
    *bytes = (uint32_t)(std::min<uint64_t>)(*bytes, m.width - (va - m.base));
    return m.data + (va - m.base);
}

const Uses* Make(Pipeline& record, uint64_t pso, uint64_t layout, bool compute)
{
    std::lock_guard l(g_make);
    if (const Uses* const made = record.uses.load(std::memory_order_acquire)) return made;
    struct One {
        uint8_t param;
        uint32_t bytes;
        bool carrier;
    };
    std::vector<One> found;
    const auto add = [&](const CbSizes* sizes, const RegFile& registers, bool vertex) {
        if (!sizes) return;
        for (const CbSizes::One& cb : sizes->all) {
            const RegBind at = registers[cb.reg];
            const bool carrier = !vertex && cb.bytes >= kSmallest && cb.bytes <= kSmall;
            if (at.param >= 64 || at.is_table || (!carrier && cb.bytes < kView) || cb.bytes == kBoneCBBytes) continue;
            const auto same = std::ranges::find(found, at.param, &One::param);
            if (same == found.end())
                found.push_back({ at.param, cb.bytes, carrier });
            else
                *same = { at.param, (std::max)(same->bytes, cb.bytes), same->carrier || carrier };
        }
    };
    g_layouts.WithRegMap(layout, [&](const LayoutRegMap& m) {
        if (compute) {
            const auto i = g_compute.find(pso);
            add(i == g_compute.end() ? nullptr : &i->second, m.b_cs, false);
        } else {
            add(g_pipelines.Cbuffers(pso, 'v'), m.b_vs, true);
            add(g_pipelines.Cbuffers(pso, 'p'), m.b_ps, false);
        }
    });
    auto uses = std::make_unique<Uses>();
    uses->count = (uint32_t)found.size();
    uses->all = std::make_unique<Use[]>(found.size());
    for (size_t i = 0; i < found.size(); ++i) {
        uses->all[i].param = found[i].param;
        uses->all[i].bytes = found[i].bytes;
        uses->all[i].carrier = found[i].carrier;
    }
    const Uses* const made = uses.get();
    g_made.push_back(std::move(uses));
    record.uses.store(made, std::memory_order_release);
    g_any_uses.store(true, std::memory_order_relaxed);
    return made;
}

int64_t Ticks()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

enum class Reason : uint8_t { None, View, OddView, Carries, New };

Reason Worth(const Use& use)
{
    if (use.bytes >= kView && Camera::Wants(use.bytes)) {
        const uint32_t view = g_view_bytes.load(std::memory_order_relaxed);
        if (!view || use.bytes == view) return Reason::View;
        if (!use.carrier) return Reason::OddView;
    }
    if (!use.carrier || g_view_frame.load(std::memory_order_relaxed) != g_frame_id) return Reason::None;
    const uint8_t looks = use.looks.load(std::memory_order_relaxed);
    if ((looks >= kGiveUp && looks != kCarries) || !Camera::Wants(use.bytes)) return Reason::None;
    return looks == kCarries ? Reason::Carries : Reason::New;
}

void Look(Use& use, const RootCbvBind& cb)
{
    Done& done = t_done;
    if (done.va[use.param] == cb.va && done.frame[use.param] == g_frame_id) return;
    const Reason why = Worth(use);
    if (why == Reason::None) return;
    done.va[use.param] = cb.va;
    done.frame[use.param] = g_frame_id;
    if (!g_visited.First(cb.va, g_frame_id)) return;
    if (why == Reason::OddView && g_odd_views.fetch_add(1, std::memory_order_relaxed) >= kOddViews) return;
    if (why == Reason::New && g_new_uses.fetch_add(1, std::memory_order_relaxed) >= kNewUses) return;
    const int64_t t0 = Ticks();
    uint32_t bytes = use.bytes;
    uint8_t* const data = At(cb.res, cb.va, &bytes);
    if (!data) return;
    const Camera::Kind kind = Camera::Patch(data, bytes);
    if (kind == Camera::Kind::View || kind == Camera::Kind::Ours) {
        g_view_bytes.store(use.bytes, std::memory_order_relaxed);
        g_view_frame.store(g_frame_id, std::memory_order_relaxed);
        g_views.fetch_add(kind == Camera::Kind::View, std::memory_order_relaxed);
    } else if (kind == Camera::Kind::Carried) {
        use.looks.store(kCarries, std::memory_order_relaxed);
        g_carried.fetch_add(1, std::memory_order_relaxed);
    } else if (why == Reason::New) {
        uint8_t looks = use.looks.load(std::memory_order_relaxed);
        if (looks < kGiveUp) use.looks.compare_exchange_strong(looks, (uint8_t)(looks + 1));
    }
    g_looks.fetch_add(1, std::memory_order_relaxed);
    g_bytes.fetch_add(bytes, std::memory_order_relaxed);
    g_ticks.fetch_add((uint64_t)(Ticks() - t0), std::memory_order_relaxed);
}

void Root(const CmdRootArgs& root, const CmdCbvBinds& cbvs, uint64_t pso, bool compute)
{
    if (!pso || !root.layout) return;
    Pipeline* const record = g_uses.Get(pso);
    if (!record) return;
    const Uses* uses = record->uses.load(std::memory_order_acquire);
    if (!uses) uses = Make(*record, pso, root.layout, compute);
    for (uint32_t i = 0; i < uses->count; ++i) {
        Use& use = uses->all[i];
        const RootCbvBind& cb = cbvs.binds[use.param];
        if (root.kind[use.param] == CmdRootArgs::kCbv && cb.res && cb.va && cb.va == root.value[use.param])
            Look(use, cb);
    }
}

// Whether anything can ask for another camera in this run. Its settings may be made later and read with F10: what
// compute shaders declare is then not known for the pipelines made before.
bool Expected()
{
    static const bool s_expected = [] {
        for (const wchar_t* const file : { L"\\mira-camera.ini", L"\\mira-stage.ini" })
            if (GetFileAttributesW((g_addon.wwmi_dir + file).c_str()) != INVALID_FILE_ATTRIBUTES) return true;
        return false;
    }();
    return s_expected;
}

bool OnIndirect(command_list* cmd_list, indirect_command, resource, uint64_t, uint32_t, uint32_t)
{
    if ((g_watch.load(std::memory_order_relaxed) & kWatchCamera) && cmd_list->get_device() == g_addon.reshade_device)
        LookAtConstants(cmd_list, g_command_lists.Gfx(cmd_list).last == CmdState::Bound::Compute);
    return false;
}
} // namespace

void LookAtConstants(command_list* cmd_list, bool compute)
{
    const CmdBlock* const b = g_command_lists.Block(cmd_list);
    if (!b || g_addon.disabled || g_addon.faulted) return;
    if (compute)
        Root(b->cmp_root, b->cbv, b->gfx.cmp_pso, true);
    else
        Root(b->gfx_root, b->cbv, b->gfx.gfx_pso, false);
}

void RegisterEvents()
{
    if (Expected()) reshade::register_event<reshade::addon_event::draw_or_dispatch_indirect>(OnIndirect);
    RegisterInputEvents();
}

void NotePipeline(uint32_t count, const pipeline_subobject* subobjects, pipeline pipeline)
{
    if (!Expected()) return;
    for (uint32_t i = 0; i < count; ++i) {
        if (subobjects[i].type != pipeline_subobject_type::compute_shader) continue;
        const auto* const shader = static_cast<const shader_desc*>(subobjects[i].data);
        std::vector<DxilCbuf> declared;
        if (!shader || !shader->code_size || !DxilCbuffers(shader->code, shader->code_size, declared)) return;
        CbSizes sizes;
        for (const DxilCbuf& cb : declared)
            if (cb.space == 0) sizes.Set(cb.reg, cb.bytes);
        std::lock_guard l(g_make);
        g_compute.insert_or_assign(pipeline.handle, std::move(sizes));
    }
}

void ForgetPipeline(pipeline pipeline)
{
    if (g_any_uses.load(std::memory_order_relaxed))
        if (Pipeline* const record = g_uses.Find(pipeline.handle)) record->uses.store(nullptr);
    if (!Expected()) return;
    std::lock_guard l(g_make);
    g_compute.erase(pipeline.handle);
}

void ForgetResource(ID3D12Resource* res)
{
    if (!g_any_mapped.load(std::memory_order_relaxed)) return;
    std::unique_lock l(g_map_mutex);
    g_mapped.erase(res);
}

CameraCost TakeCameraCost()
{
    static const double s_us = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return 1e6 / (double)f.QuadPart;
    }();
    return { g_views.exchange(0), g_carried.exchange(0), g_looks.exchange(0), g_bytes.exchange(0),
        (double)g_ticks.exchange(0) * s_us };
}

uint32_t CameraStep()
{
    static uint32_t s_frames = 0;
    const bool on = Camera::Watching();
    if (on) {
        g_visited.Make();
        g_odd_views.store(0, std::memory_order_relaxed);
        g_new_uses.store(0, std::memory_order_relaxed);
        ++s_frames;
    }
    if (s_frames && (!on || s_frames >= 600)) {
        const CameraCost c = TakeCameraCost();
        if (c.views)
            logger::write("CAMERA: %u frame(s): a frame has %.1f View(s) and %.1f other constants written, %.1f buffers "
                          "read, %.1f KB in all, in %.0f us",
                s_frames, (double)c.views / s_frames, (double)c.carried / s_frames, (double)c.looks / s_frames,
                (double)c.bytes / 1024 / s_frames, c.us / s_frames);
        s_frames = 0;
    }
    return on ? kWatchCamera : 0;
}

} // namespace MiraDx12
