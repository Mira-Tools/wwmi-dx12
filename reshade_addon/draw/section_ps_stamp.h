#pragma once
// A section's own `ps-tN = ResourceX` / `ps-tN = null` stamped into the injected draw's table.
#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>
#include <d3d12.h>
#include <reshade.hpp>
#include "../hooks/descriptor_shadow.h" // HeapKey
#include "../hooks/command_list_registry.h" // RootParam
#include "../mods/layout_registry.h" // RegBind
#include "../mods/port_section.h" // PortHooks::ThisWrites

struct SectionPsSlot {
    unsigned reg = 0;
    uint8_t param = 0;
    uint32_t offset = 0;
    uint64_t heap = 0;
    uint32_t slot = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE src{ 0 };
    ID3D12Resource* res = nullptr;
    bool stored = false; // res is in the texture store: checked after the stamp
};
// The section's own ps-tN for one injected draw, each resolved to the slot of the game's table it lands in.
struct SectionPsStamps {
    std::vector<SectionPsSlot> slots;
    bool shared = false; // an earlier draw of this frame stamped one of these slots with another view
    int dm = -1;
    int comp = -1;
    void QueueForShadow() const; // the draw's next private-table bind writes them
};

// The view each descriptor slot holds for a draw of this frame. A record of an earlier frame is as good as none: nothing
// is cleared from frame to frame, and nothing allocated once there is room for a frame's slots.
class FrameSlots {
public:
    void Begin(uint32_t frame) // at each use
    {
        if (frame == frame_ && epoch_) return;
        frame_ = frame;
        ++epoch_;
        used_ = 0;
    }
    const uint64_t* Find(const HeapKey& key) const // null: none yet
    {
        const Record& r = at_[PlaceOf(key)];
        return r.epoch == epoch_ ? &r.view : nullptr;
    }
    uint64_t& Get(const HeapKey& key, uint64_t view) // `view` if there was none
    {
        if ((used_ + 1) * 2 > at_.size()) Grow();
        Record& r = at_[PlaceOf(key)];
        if (r.epoch != epoch_) {
            r = { key.heap, key.offset, epoch_, view };
            ++used_;
        }
        return r.view;
    }

private:
    struct Record {
        uint64_t heap = 0;
        uint32_t offset = 0;
        uint32_t epoch = 0;
        uint64_t view = 0;
    };
    size_t PlaceOf(const HeapKey& key) const // where it is or would be
    {
        size_t i = (size_t)((key.heap ^ key.offset) * 0x9E3779B97F4A7C15ull >> 32);
        for (;; ++i) {
            const Record& r = at_[i &= at_.size() - 1];
            if (r.epoch != epoch_ || (r.heap == key.heap && r.offset == key.offset)) return i;
        }
    }
    void Grow()
    {
        std::vector<Record> was(at_.size() * 2);
        was.swap(at_);
        for (const Record& r : was)
            if (r.epoch == epoch_) at_[PlaceOf({ r.heap, r.offset })] = r;
    }
    std::vector<Record> at_ = std::vector<Record>(1024); // a power of two
    size_t used_ = 0;
    uint32_t frame_ = 0;
    uint32_t epoch_ = 0; // 0 = no frame begun
};

// What was stamped where this frame (so a second draw on the same slot binds through a private table), and the
// largest the game's own texture has been at each (component, register) for the A20 mip distance.
class SectionPsStamper {
public:
    SectionPsStamps Plan(reshade::api::command_list* cmd_list, uint32_t gen0, const PortHooks::ThisWrites& by_this,
        int dm, int comp);
    void StampInPlace(const SectionPsStamps& stamps);

private:
    static constexpr uint64_t kReadAsBound = 1; // in stamped_: a draw read the slot unstamped
    struct PerSet;
    unsigned GameMip(int dm, int comp, unsigned reg, const HeapKey& at);
    void PlanStamps(SectionPsStamps& out, reshade::api::device* dev, const RootParam* root, const RegFile& t_ps,
        uint64_t pso, uint64_t layh, uint32_t gen0, const PortHooks::ThisWrites& by_this);
    void NoteReads(SectionPsStamps& out, reshade::api::device* dev, const CmdState& gs, const RegFile& t_ps,
        uint64_t layh, uint64_t reads);

    std::mutex stamped_mutex_;
    FrameSlots stamped_;
    std::shared_mutex game_side_mutex_;
};
extern SectionPsStamper g_ps_stamps;
