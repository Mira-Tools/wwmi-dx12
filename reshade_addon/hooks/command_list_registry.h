#pragma once
#include <reshade.hpp>
#include <d3d12.h>
#include <mutex>
#include <atomic>
#include <unordered_map>
#include <vector>
#include <array>
#include <cstdint>
#include "../core/set_life.h"
#include "../instrumentation/profiler.h"

class ModSet;

struct ComputeBindNote {
    uint64_t layout = 0; // the signature this binding belongs to
    uint32_t frame = 0;
    uint32_t seq = 0;
};
struct RootParam {
    reshade::api::descriptor_table table = {};
    reshade::api::descriptor_table ctable = {};
    ComputeBindNote ctable_note;
    uint64_t va = 0;
    ID3D12Resource* res = nullptr; // owning resource of a root SRV/UAV (morph matcher: offset-proof identity)
    uint8_t desc_type = 0;

    // The table a DISPATCH sees: the compute-bound one, else the shared one.
    reshade::api::descriptor_table compute_table() const { return ctable.handle ? ctable : table; }
};
// The buffer of the game that an address lies in, how far, and how big the buffer is (resource_tracker.cpp); null when it
// is none.
ID3D12Resource* GameBufferAt(uint64_t va, uint64_t* offset, uint64_t* bytes);

// What the game bound at an address. Its buffer, and how big that is, are asked for when a draw of ours wants them, not
// at the bind: the game binds a dozen of these per draw, and few draws are ours.
class BoundBuffer {
public:
    uint64_t va = 0;
    __declspec(property(get = Resource, put = SetResource)) ID3D12Resource* res;
    __declspec(property(get = Offset)) uint64_t offset; // of va in res

    BoundBuffer() = default;
    explicit BoundBuffer(uint64_t at)
        : va(at)
    {}
    BoundBuffer(uint64_t at, ID3D12Resource* of, uint64_t by)
        : va(at),
          res_(of),
          offset_(by),
          known_(true)
    {}
    ID3D12Resource* Resource() const
    {
        if (!known_) Find();
        return res_;
    }
    void SetResource(ID3D12Resource* of)
    {
        res_ = of;
        offset_ = 0;
        width_ = 0;
        known_ = true;
    }
    uint64_t Offset() const
    {
        if (!known_) Find();
        return offset_;
    }
    uint64_t ResWidth() const // the resource's own width
    {
        if (!known_) Find();
        if (!width_ && res_) width_ = res_->GetDesc().Width;
        return width_;
    }
    uint32_t Size() const // from va to the resource's end
    {
        const uint64_t w = ResWidth();
        return w > offset_ ? (uint32_t)(w - offset_) : 0u;
    }

private:
    void Find() const
    {
        if (va) res_ = GameBufferAt(va, &offset_, &width_);
        known_ = true;
    }
    mutable ID3D12Resource* res_ = nullptr;
    mutable uint64_t offset_ = 0;
    mutable uint64_t width_ = 0;
    mutable bool known_ = false;
};
struct VertexBind : BoundBuffer {
    uint32_t stride = 0; // for restoring the game's VBVs after our override
};
struct IndexBind : BoundBuffer { // the game's, to restore; the frame dump needs the object, not just the VA
    uint32_t index_bytes = 0;
};

// The hashes of the shaders in the pipeline bound last, 0 = none.
struct BoundShaders {
    uint64_t vs = 0;
    uint64_t ps = 0;
    uint64_t gs = 0;
    uint64_t cs = 0;
};

constexpr unsigned kSectionTexRegs = 9; // ps-t0..t8: the game's textures a component section sees

// Per list: where the last character draw that read each of those registers found its texture (draw_sectex.cpp
// CarryPsReads), and the root signature, of which recording, the registers' places were taken from.
struct PsCarry {
    struct Slot {
        reshade::api::descriptor_table table = {};
        uint32_t offset = 0;
        uint64_t gen = 0; // the recording it was noted in (CommandListRegistry::Gen)
    };
    Slot slot[kSectionTexRegs];
    uint64_t layout = 0;
    uint64_t layout_gen = 0;
    uint8_t param[kSectionTexRegs] = {};
    uint32_t offset[kSectionTexRegs] = {};
};

struct CmdState {
    RootParam root[64];
    uint32_t ctable_seq_next = 0;
    VertexBind vb[16];
    IndexBind ib;
    BoundShaders shaders;
    bool skinned = false; // the bound graphics pipeline takes bone indices per vertex
    uint64_t gfx_pso = 0; // currently-bound graphics PSO (reshade pipeline handle == ID3D12PipelineState*)
    uint64_t gfx_set = 0; // what is actually set in its place (the UID-cut or decensor variant); 0 = gfx_pso itself
    uint64_t gfx_restore() const { return gfx_set ? gfx_set : gfx_pso; }
    uint64_t cmp_pso = 0;
    uint64_t rt_pso = 0; // the ray-tracing state object
    enum class Bound : uint8_t { None, Graphics, Compute, RayTracing };
    Bound last = Bound::None; // which of the three was set last: D3D12 has one slot for them all

    D3D12_VIEWPORT vp[16] = {};
    uint32_t vp_count = 0;
    D3D12_RECT scissor[16] = {};
    uint32_t scissor_count = 0;
    uint32_t topology = 0; // 0 = never seen
    float blend_factor[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    bool blend_factor_set = false;
    uint32_t stencil_ref = 0;
    bool stencil_ref_set = false;
    PsCarry ps_carry;
};

struct RootCbvBind : BoundBuffer {
    static constexpr uint32_t kToEnd = 0xFFFFFFFFu;
    uint32_t given = 0; // the bytes named with it; kToEnd = up to the resource's end, as every root CBV is bound
    RootCbvBind() = default;
    explicit RootCbvBind(uint64_t at)
        : BoundBuffer(at),
          given(kToEnd)
    {}
    RootCbvBind(ID3D12Resource* of, uint64_t at, uint64_t by, uint32_t bytes)
        : BoundBuffer(at, of, by),
          given(bytes)
    {}
    uint32_t Size() const // 0 = extent unknown
    {
        if (given != kToEnd || !res) return given;
        const uint64_t left = ResWidth() > offset ? ResWidth() - offset : 0;
        return left <= kToEnd ? (uint32_t)left : 0u;
    }
};
struct CmdCbvBinds {
    RootCbvBind binds[64];
};

// The game's root signature and every root argument it set on it, to put back after work of ours bound its own on the
// game's list: graphics for a draw (draw_restore.cpp RestoreGameRoot), compute for a dispatch (compute_restore.h).
struct CmdRootArgs {
    enum Kind : uint8_t { kNone, kTable, kCbv, kSrv, kUav };
    struct Constant {
        uint8_t param = 0;
        uint8_t offset = 0;
        uint32_t value = 0;
    };
    uint64_t layout = 0;
    Kind kind[64] = {};
    uint64_t value[64] = {}; // the table's GPU handle, or the buffer's address
    Constant constants[64]; // a root signature holds at most 64 DWORDs
    uint32_t constant_count = 0;
};

// A buffer of ours bound in the place of the game's, which is to come back or to be looked at (mira/stage.cpp).
struct CmdStandIn {
    uint64_t ours = 0; // standing while the root argument has this value
    RootCbvBind game;
};

struct CmdRT {
    uint32_t rtv_count = 0;
    bool has_dsv = false;
    uint64_t dsv = 0;
    uint32_t pass_gen = 0;
    uint64_t rtv[8] = {}; // D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT
    bool valid = false;
};

// A buffer the game transitioned to UNORDERED_ACCESS on this list, this frame or the previous one.
struct UavNote {
    uint64_t res;
    uint32_t frame;
};
struct HeapBind {
    ID3D12DescriptorHeap* heap = nullptr;
    uint64_t lo = 0;
    uint64_t hi = 0;
    bool fresh = false;
};
using CmdHeaps = std::array<HeapBind, 2>; // by heap type: CBV_SRV_UAV, sampler
#ifdef WWMI_DEBUG
struct BbNote {
    uint64_t res = 0;
    uint32_t old_s = 0;
    uint32_t new_s = 0;
};
#endif
struct CmdBlock {
    CmdState gfx;
    CmdCbvBinds cbv;
    CmdRT rt;
    CmdHeaps heaps;
    uint64_t gfx_layout = 0; // active graphics root signature for this list
    uint64_t cmp_layout = 0; // ... and the compute one
    CmdRootArgs gfx_root;
    CmdRootArgs cmp_root;
    CmdStandIn stage[3]; // vs-cb3, vs-cb4, cs-cb0
    uint64_t gen = 1;
    uint64_t drew_gen = 0; // the recording (gen) a game draw was recorded in
    uint64_t frame_end_gen = 0; // the recording a back-buffer-sized texture went to COMMON in: the game's frame end
    bool bypassed = false; // reset while A1 was on: this recording stays the game's own until the next reset
    ListPins<ModSet> mod_pins;
    std::vector<UavNote>
        uav_recent; // most recent last; written by on_barrier, read at dispatch, both on the recording thread
#ifdef WWMI_DEBUG
    std::vector<BbNote>
        bb_notes; // B23: back-buffer-sized textures moved to or from COMMON in recording bb_notes_gen (BBCOMMON)
    uint64_t bb_notes_gen = 0;
    bool cmp_put_back = false; // CMPKEPT: cmp_root went back after work of ours, and the game has set no other since
#endif
};

struct LastCmdBlock {
    const void* list = nullptr;
    CmdBlock* block = nullptr;
};
inline constinit thread_local LastCmdBlock t_last_block{}; // the list this thread asked for last

// What the game has bound on each command list, as the bind hooks wrote it down: one CmdBlock per list, made
// once and never freed, found without a lock. A null list has a state of its own under a mutex.
class CommandListRegistry {
public:
    // Find-or-create. nullptr only for a null list. Every hook begins here, most often with the list it had last.
    CmdBlock* Block(const void* cmd_list)
    {
        const LastCmdBlock& last = t_last_block;
        return cmd_list == last.list ? last.block : Other(cmd_list);
    }
    CmdState& Gfx(const void* cmd_list)
    {
        CmdBlock* const b = Block(cmd_list);
        return b ? b->gfx : NullGfx();
    }
    CmdCbvBinds& Cbv(const void* cmd_list)
    {
        CmdBlock* const b = Block(cmd_list);
        return b ? b->cbv : NullCbv();
    }
    CmdRT& Rt(const void* cmd_list);
    CmdHeaps& Heaps(const void* cmd_list);
    uint64_t& GfxLayout(const void* cmd_list);
    uint64_t& CmpLayout(const void* cmd_list);
    CmdRootArgs& GfxRoot(const void* cmd_list);
    CmdRootArgs* CmpRoot(const void* cmd_list); // nullptr only for a null list
    const BoundShaders& Shaders(const void* cmd_list) { return Gfx(cmd_list).shaders; }
    // 0 for a null list: the port then keeps its old carry-over instead of guessing a recording.
    uint64_t Gen(const void* cmd_list);
    // A game draw in the list's current recording: its submission is game work a step can follow (present_hook.cpp).
    // False for a recording begun while A1 was on: nothing of ours runs in it.
    bool NoteDraw(const void* cmd_list);
    bool Bypassed(const void* cmd_list);
    bool DrewThisRecording(const void* cmd_list);
    bool EndsGameFrame(const void* cmd_list);
    // A new render pass (a depth target bound): its generation.
    uint32_t NextRtPass();
    // A destroyed PSO is bound nowhere.
    void ForgetPipeline(uint64_t pso);
    template <class F> void ForEach(F&& fn)
    {
        const BlockMap::Tab* t = blocks_.tab.load(std::memory_order_acquire);
        for (uint32_t i = 0; i < t->cap; ++i) {
            if (t->e[i].key.load(std::memory_order_acquire) == 0) continue;
            if (CmdBlock* b = t->e[i].val.load(std::memory_order_acquire)) fn(*b);
        }
    }

private:
    struct BlockMap {
        struct Entry {
            std::atomic<uintptr_t> key;
            std::atomic<CmdBlock*> val;
        };
        struct Tab {
            uint32_t cap;
            Entry* e;
        };
        std::atomic<Tab*> tab{ new Tab{ 1u << 13, new Entry[1u << 13]() } };
        std::mutex add;
        uint32_t used = 0; // under add
        static uint32_t hash(uintptr_t k, uint32_t cap);
        static CmdBlock* find_in(const Tab* t, uintptr_t key);
        static void put_in(Tab* t, uintptr_t key, CmdBlock* b);
        CmdBlock* get(uintptr_t key);
    };
    CmdBlock* Other(const void* cmd_list);
    CmdState& NullGfx();
    CmdCbvBinds& NullCbv();

    BlockMap blocks_;
    std::mutex null_mutex_; // guards null_block_'s making
    CmdBlock* null_block_ = nullptr; // a null list's state
    std::atomic<uint32_t> rt_pass_gen_{ 0 };
};
extern CommandListRegistry g_command_lists;

// Lists this thread began recording. A submission this thread made before its last Reset has reached the queue:
// ReShade raises every list's execute event first and submits the batch after them.
inline thread_local uint64_t t_list_resets = 0;

// After ID3D12GraphicsCommandList::Reset: the list carries nothing, and neither does our record of it.
void on_reset_command_list(reshade::api::command_list* cmd_list);
void on_destroy_command_list(reshade::api::command_list* cmd_list);
void on_close_command_list(reshade::api::command_list* cmd_list);
void on_execute_command_list(reshade::api::command_queue* queue, reshade::api::command_list* cmd_list);
