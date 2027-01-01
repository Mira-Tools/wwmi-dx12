#pragma once
// Reads the index and vertex buffers of the game's meshes: a copy recorded into the present pass's own list, mapped
// once that list's fence passed. Nobody waits for it, and one copy is under way at a time.
#include "engine/match_port.h"
#include <d3d12.h>
#include <wrl/client.h>
#include <deque>
#include <functional>
#include <mutex>
#include <span>
#include <vector>

namespace MiraDx12 {

// Copies what lies at an address of the game into a readback buffer of ours. Later: the memory is not resident yet.
enum class ReadCopy : uint8_t { Done, Later, Never };
ReadCopy CopyForReading(ID3D12Device* dev, ID3D12GraphicsCommandList* cl, ID3D12Resource* to, uint64_t at,
    ID3D12Resource* from, uint64_t va, uint64_t bytes);

class MeshReader {
public:
    struct Indices {
        ID3D12Resource* res = nullptr;
        uint64_t va = 0; // of the first
        uint32_t bytes = 2; // each
    };
    struct Vertices {
        ID3D12Resource* res = nullptr;
        uint64_t va = 0;
        uint32_t stride = 0;
    };
    // Answers come on the thread that calls Poll, without the reader's lock.
    std::function<void(uint64_t mesh, uint32_t reach, uint32_t vertices)> on_reach; // 0 = not read
    std::function<void(unsigned start, uint32_t hash, std::span<const uint32_t> counts, bool lost)>
        on_bones; // lost: ask again

    // How many vertices the first `reach` indices of a mesh go up to.
    void Reach(uint64_t mesh, const Indices& ib, uint32_t reach);
    // The highest bone plus one of each segment, from the stream that has the bones. `start` comes back with them.
    void Bones(unsigned start, uint32_t hash, const Indices& ib, const Vertices& vb,
        std::span<const MiraPort::BlendIndices> blend, std::vector<MiraPort::Segment> segments, int32_t base_vertex);

    bool Busy() const { return busy_.load(std::memory_order_relaxed); }
    void Poll();
    void Record(ID3D12Device* dev, ID3D12GraphicsCommandList* cl);
    void Submitted(ID3D12Fence* fence, uint64_t value);
    void NotSubmitted();
    // The game frees or writes over this memory.
    void Forget(uint64_t va, uint64_t bytes);
    // Nobody wants the bones any more that were asked for so far.
    void DropBones();

private:
    struct Span {
        uint64_t va = 0;
        uint64_t bytes = 0;
        bool Meets(const Span& o) const { return va < o.va + o.bytes && o.va < va + bytes; }
    };
    struct Job {
        bool bones = false;
        unsigned start = 0;
        uint64_t mesh = 0;
        uint32_t hash = 0;
        uint32_t reach = 0;
        Microsoft::WRL::ComPtr<ID3D12Resource> ib;
        Microsoft::WRL::ComPtr<ID3D12Resource> vb;
        Indices indices;
        Vertices vertices;
        std::vector<MiraPort::BlendIndices> blend;
        std::vector<MiraPort::Segment> segments;
        int32_t base_vertex = 0;
        std::vector<std::vector<uint32_t>> used; // by segment, once the indices were read: the vertices come next
        uint32_t first_vertex = 0; // that any of them uses, and the last
        uint32_t last_vertex = 0;
        std::vector<uint32_t> counts; // the answer
        bool failed = false;
        bool lost = false; // its memory was freed or written over before all of it was copied, or it was dropped

        bool LastCopy() const { return !bones || !used.empty(); }
        Span Copy() const; // what the step it is at copies
        bool Needs(const Span& gone, bool copied) const;
    };
    void Add(Job job);
    static bool Read(Job& job, const uint8_t* data); // true: done

    std::atomic<bool> busy_{ false };
    // Used by the thread that steps alone:
    enum class Flight : uint8_t { None, Recorded, Submitted } flight_ = Flight::None;
    Microsoft::WRL::ComPtr<ID3D12Resource> readback_;
    uint64_t readback_bytes_ = 0;
    ID3D12Fence* fence_ = nullptr; // the present pass's, which outlives this
    uint64_t value_ = 0;

    std::mutex mutex_; // guards the jobs; never held while one is read
    std::deque<Job> jobs_; // the front one is the one under way
    bool copied_ = false; // its copy was submitted
};

} // namespace MiraDx12
