#pragma once
#include <reshade.hpp> // the pipeline_layout_param the walkers below take
#include <d3d12.h>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <cstdint>
#include "../core/handle_table.h"
#include "target_class.h" // RegisterFileWidth / TargetClass -- LayoutRegMap's array widths
#include "../instrumentation/diag_gate.h" // g_frame_id -- TableStartOf's memo

struct LayoutTableParam {
    uint8_t param;
    uint8_t kind;
    uint8_t is_srv;
    uint32_t count;
    uint32_t base_reg;
};

constexpr uint32_t kTexScanMin = 128;
constexpr uint32_t kTexScanMax = 512;

struct TableStart {
    uint64_t heap = 0;
    uint32_t base = 0;
    explicit operator bool() const { return heap != 0; }
    ID3D12DescriptorHeap* Heap() const { return reinterpret_cast<ID3D12DescriptorHeap*>(heap); }
};
inline TableStart TableStartOf(reshade::api::device* dev, reshade::api::descriptor_table tab)
{
    TableStart ts;
    if (!tab.handle) return ts;
    struct Memo {
        uint64_t table = 0;
        uint32_t frame = 0;
        TableStart ts;
    };
    thread_local Memo t_memo[16];
    thread_local unsigned t_next = 0;
    for (const Memo& m : t_memo)
        if (m.table == tab.handle && m.frame == g_frame_id) return m.ts;
    reshade::api::descriptor_heap dh = { 0 };
    dev->get_descriptor_heap_offset(tab, 0, 0, &dh, &ts.base);
    ts.heap = dh.handle;
    Memo& m = t_memo[t_next++ & 15];
    m.table = tab.handle;
    m.frame = g_frame_id;
    m.ts = ts;
    return ts;
}

struct CsCbvRoots {
    int reg[16];
};

struct U0CsTable {
    uint8_t param;
    uint32_t offset;
}; // ...or as (table param, descriptor offset)

struct RegBind {
    uint8_t param = 0xFF; // root parameter index
    uint32_t offset = 0; // descriptor offset WITHIN the table (0 for a root/push descriptor)
    bool is_table = false; // false = root descriptor (read from root[].va / CommandListRegistry::Cbv), true = table
};
// The registers of one kind a root signature declares, by range. Where two ranges declare a register, the first wins.
class RegFile {
public:
    void Declare(uint32_t first, uint32_t count, const RegBind& at) { ranges_.push_back({ first, count, at }); }
    RegBind operator[](uint32_t reg) const // param 0xFF: not declared
    {
        for (const Range& r : ranges_)
            if (reg - r.first < r.count) return r.At(reg - r.first);
        return {};
    }
    void CopyTo(RegBind* out, uint32_t n) const // registers 0..n-1
    {
        for (uint32_t i = 0; i < n; ++i) out[i] = {};
        for (auto r = ranges_.rbegin(); r != ranges_.rend(); ++r)
            for (uint32_t k = 0; r->first < n && k < r->count && k < n - r->first; ++k) out[r->first + k] = r->At(k);
    }
    template <class F> void ForEach(F f) const // f(register, RegBind), each declared one
    {
        for (const Range& r : ranges_)
            for (uint32_t k = 0; k < r.count; ++k) {
                const RegBind b = (*this)[r.first + k];
                if (b.param == r.at.param && b.offset == r.At(k).offset) f(r.first + k, b);
            }
    }

private:
    struct Range {
        uint32_t first;
        uint32_t count;
        RegBind at; // of `first`
        RegBind At(uint32_t k) const { return { at.param, at.is_table ? at.offset + k : at.offset, at.is_table }; }
    };
    std::vector<Range> ranges_;
};
struct LayoutRegMap {
    RegFile t_cs;
    RegFile u_cs;
    RegFile b_cs; // compute-visible
    RegFile t_gfx;
    RegFile u_gfx;
    RegFile b_gfx; // graphics-visible (vs/ps/...)
    RegFile t_vs;
    RegFile t_ps; // per stage: the frame dump's vs-tN / ps-tN
    RegFile b_vs; // per stage: the game declares one root
    RegFile b_ps;
    bool built = false;
};

// What every root signature the game creates actually declares: which root parameter carries which shader
// register, which parameters are tables and what each table holds. Walked once at creation; read at every draw
// and dispatch that would otherwise have to guess.
class LayoutRegistry {
public:
    void Register(uint32_t count, const reshade::api::pipeline_layout_param* params, uint64_t layout);
    void Forget(uint64_t layout);

    // The root parameters of the skeleton CBs, b4 (current) and b3 (previous): written only when the layout
    // declares them.
    void BoneRoots(uint64_t layout, int* b4, int* b3);
    // The drawn object's own CB (vs-b2) as a root parameter, -1 when none.
    int ObjectCbRoot(uint64_t layout);
    // The compute-visible cb0 and u0 as root parameters, -1 when none.
    int CsCb0Root(uint64_t layout);
    int CsU0Root(uint64_t layout);
    // The compute u0 as a table entry; false when the layout has none (*out untouched).
    bool U0Table(uint64_t layout, U0CsTable* out);
    // The compute-visible cb0..cb15 root parameters; false when the layout declares none.
    bool CsCbvRootsOf(uint64_t layout, CsCbvRoots* out);
    // How many descriptors of each table parameter a texture scan may read: the declared count, within bounds.
    void TexScanLens(uint64_t layout, uint32_t (&out)[64]);
    // f(const std::vector<LayoutTableParam>&); false when the layout has no table record.
    template <class F> bool WithTables(uint64_t layout, F f)
    {
        const Layout* const l = Find(layout);
        if (!l || l->tables.empty()) return false;
        f(l->tables);
        return true;
    }
    // f(const LayoutRegMap&); false when the layout has no register map.
    template <class F> bool WithRegMap(uint64_t layout, F f)
    {
        const Layout* const l = Find(layout);
        if (!l) return false;
        f(l->map);
        return true;
    }

private:
    // One root signature, read by every recording thread without a lock: built whole, then published, and never
    // changed or freed after (a reader may still be in it; a game makes a few hundred in a session).
    struct Layout {
        int b4 = -1; // root CBV b4 -- the CURRENT skeleton
        int b3 = -1; // ...and the previous one
        int b2 = -1; // root CBV b2 -- the drawn object's own: one address per copy
        int b0cs = -1; // ...the compute-visible b0
        int u0cs = -1; // compute UAV u0 as a ROOT param
        bool has_cs_cbvs = false;
        CsCbvRoots cs_cbvs{}; // b0..b15, compute
        bool has_u0_table = false;
        U0CsTable u0_table{};
        std::vector<LayoutTableParam> tables;
        uint32_t scan[64];
        LayoutRegMap map;
    };
    struct Slot {
        std::atomic<const Layout*> now{ nullptr };
        int dead_b4 = kNoDead; // under mutex_: a destroyed layout's b4 root, for the recycle report
        static constexpr int kNoDead = -2;
    };
    const Layout* Find(uint64_t layout) const
    {
        const Slot* const s = slots_.Find(layout);
        return s ? s->now.load(std::memory_order_acquire) : nullptr;
    }

    HandleTable<Slot> slots_;
    std::mutex mutex_; // guards the writers' own records
    uint32_t recycled_ = 0;
};
extern LayoutRegistry g_layouts;

void on_init_pipeline_layout(reshade::api::device*, uint32_t count, const reshade::api::pipeline_layout_param* params,
    reshade::api::pipeline_layout layout);
void on_destroy_pipeline_layout(reshade::api::device*, reshade::api::pipeline_layout layout);
