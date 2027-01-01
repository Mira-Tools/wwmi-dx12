#pragma once
// What the stage keeps for the threads that record: the bone tables it made, in an upload heap, and what it decided
// for the draws of a frame.
#include "../core/d3d12_buffer.h"
#include "../core/gpu_progress.h"
#include "../hooks/command_list_registry.h"
#include "../mods/game_cb_reader.h"
#include <atomic>
#include <deque>
#include <memory>
#include <unordered_map>
#include <vector>

namespace MiraDx12 {

// Tables by the number of their contents. One lives as long as a list that reads it can: some frames by the add-on's
// own count, since the shadow of a part takes the table of its last picture, and then until the card is done.
class StageTables {
public:
    static constexpr uint32_t kBytes = 16384; // as large as Direct3D 11 makes them; what scripts make of one may ask for that
    static constexpr uint32_t kBlock = 64; // tables in a buffer
    static constexpr uint32_t kMost = 2048;
    static constexpr uint32_t kFrames = 8;
    static constexpr uint32_t kIdle = 600; // frames without one until the memory goes back

    // The bytes behind the ones given stay what they were. Null: there is no memory for it. Counts up when it is new.
    const RootCbvBind* Put(
        ID3D12Device* dev, uint64_t id, const void* data, uint32_t bytes, uint32_t frame, uint32_t* count = nullptr)
    {
        last_ = frame;
        if (const auto known = by_id_.find(id); known != by_id_.end()) {
            Slot& s = slots_[known->second];
            s.frame = frame;
            s.stamp = GpuStamp();
            return &s.at;
        }
        size_t i = 0;
        for (; i < slots_.size(); ++i) {
            next_ = next_ + 1 < slots_.size() ? next_ + 1 : 0;
            if (Free(slots_[next_], frame)) break;
        }
        if (i == slots_.size()) {
            if (!Grow(dev)) return nullptr;
            next_ = slots_.size() - kBlock;
        }
        Slot& s = slots_[next_];
        by_id_.erase(s.id);
        memcpy(s.to, data, bytes);
        s.id = id;
        s.frame = frame;
        s.stamp = GpuStamp();
        by_id_[id] = next_;
        ++written_;
        if (count) ++*count;
        return &s.at;
    }
    // Once a frame: room for the tables of the next one, twice as many as in this.
    void Reserve(ID3D12Device* dev, uint32_t frame)
    {
        size_t free = 0;
        for (const Slot& s : slots_) free += Free(s, frame + 1);
        if (free < (std::max)(2 * written_, (size_t)kBlock / 2)) Grow(dev);
        written_ = 0;
    }
    // Once a frame.
    void Sweep(uint32_t frame)
    {
        if (blocks_.empty() || last_ + kIdle > frame) return;
        for (const Slot& s : slots_)
            if (s.id && !GpuPassed(s.stamp)) return;
        by_id_.clear();
        slots_.clear();
        blocks_.clear();
        next_ = 0;
    }

private:
    struct Slot {
        uint64_t id = 0;
        uint32_t frame = 0;
        uint64_t stamp = 0;
        RootCbvBind at;
        uint8_t* to = nullptr;
    };
    static bool Free(const Slot& s, uint32_t frame)
    {
        return !s.id || (s.frame + kFrames < frame && GpuPassed(s.stamp));
    }
    bool Grow(ID3D12Device* dev)
    {
        if (!dev || slots_.size() + kBlock > kMost) return false;
        Microsoft::WRL::ComPtr<ID3D12Resource> made;
        uint8_t* to = nullptr;
        const D3D12_RANGE none{ 0, 0 };
        if (FAILED(CreateD3D12Buffer(dev, D3D12_HEAP_TYPE_UPLOAD, (uint64_t)kBlock * kBytes,
                D3D12_RESOURCE_STATE_GENERIC_READ, &made)) ||
            FAILED(made->Map(0, &none, reinterpret_cast<void**>(&to))) || !to)
            return false;
        for (uint32_t i = 0; i < kBlock; ++i) {
            const uint64_t offset = (uint64_t)i * kBytes;
            slots_.push_back({ 0, 0, 0,
                { made.Get(), made->GetGPUVirtualAddress() + offset, offset, RootCbvBind::kToEnd }, to + offset });
        }
        blocks_.push_back(std::move(made));
        return true;
    }

    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> blocks_;
    std::vector<Slot> slots_;
    std::unordered_map<uint64_t, size_t> by_id_;
    size_t next_ = 0;
    size_t written_ = 0; // in this frame
    uint32_t last_ = 0;
};

// The tables for a draw: [0] in vs-cb3, [1] in vs-cb4, none where the game's stays.
struct StageChoice {
    RootCbvBind to[2];
    bool Any() const { return to[0].va || to[1].va; }
};

// What was decided this frame, found without a lock by every thread that records: each pass draws the same tables
// again. Deciding is under the stage's lock.
class StageChoices {
public:
    const StageChoice* Find(uint64_t key) const
    {
        for (uint32_t i = 0; i < kReach; ++i) {
            const Cell& c = cells_[At(key, i)];
            if (c.key.load(std::memory_order_acquire) != key) continue;
            const StageChoice* const what = c.what.load(std::memory_order_acquire);
            if (c.key.load(std::memory_order_relaxed) == key) return what; // else the next frame took the cell meanwhile
        }
        return nullptr;
    }
    // Under the lock. The choice stays readable for the frames that follow.
    const StageChoice* Add(uint64_t key, const StageChoice& choice, uint32_t frame)
    {
        static constexpr StageChoice kStay{};
        const StageChoice* what = &kStay;
        if (choice.Any()) what = &kept_[frame % kFrames].emplace_back(choice);
        for (uint32_t i = 0; i < kReach; ++i) {
            const uint32_t at = At(key, i);
            if (frames_[at] == frame) continue;
            frames_[at] = frame;
            cells_[at].key.store(0, std::memory_order_relaxed);
            cells_[at].what.store(what, std::memory_order_release);
            cells_[at].key.store(key, std::memory_order_release);
            break;
        }
        return what; // without a cell the next draw of it asks again
    }
    void Begin(uint32_t frame) { kept_[frame % kFrames].clear(); }

private:
    static constexpr uint32_t kSize = 1u << 13;
    static constexpr uint32_t kReach = 16;
    static constexpr uint32_t kFrames = 4;
    static uint32_t At(uint64_t key, uint32_t i) { return ((uint32_t)(key >> 32) + i) & (kSize - 1); }
    struct Cell {
        std::atomic<uint64_t> key{ 0 };
        std::atomic<const StageChoice*> what{ nullptr };
    };
    Cell cells_[kSize];
    uint32_t frames_[kSize]{};
    std::deque<StageChoice> kept_[kFrames];
};

} // namespace MiraDx12
