#pragma once
// A mesh of the game on its way to the stage, which works out a skeleton from it: first the indices of its draws, which
// tell how many vertices there are, then those vertices. Copied in the present pass's own list and read when its fence
// has passed. Once for each mesh, one at a time.
#include "Mira/StageVertices.h"
#include "Mira/stage/cast.h"
#include <d3d12.h>
#include <wrl/client.h>
#include <atomic>
#include <memory>
#include <vector>

struct CmdState;

namespace MiraDx12 {

class StageMesh {
public:
    // At a draw of the mesh. False: what it is drawn from cannot be read.
    bool Ask(uint32_t mesh, const CmdState& drawn, const Mira::StageVertices& form, std::vector<mira::rig::Range> ranges);
    // Whether one is under way.
    bool Busy() const { return busy_.load(std::memory_order_relaxed); }
    // On the thread that steps. True once `mesh` can be read by `read`, which may throw, on any thread.
    bool Poll(uint32_t& mesh, std::function<mira::rig::Mesh()>& read);
    void Record(ID3D12Device* dev, ID3D12GraphicsCommandList* cl);
    void Submitted(ID3D12Fence* fence, uint64_t value);
    void NotSubmitted();

private:
    struct Stream {
        Microsoft::WRL::ComPtr<ID3D12Resource> res;
        uint64_t va = 0;
        uint32_t stride = 0;
        uint64_t at = 0; // in the copy
        uint64_t bytes = 0;
    };
    struct Job {
        uint32_t mesh = 0;
        Mira::StageVertices form;
        std::vector<mira::rig::Range> ranges;
        Stream indices, positions, skin;
        std::vector<uint8_t> read; // the indices
        Microsoft::WRL::ComPtr<ID3D12Resource> copy;
        enum class At : uint8_t { Wanted, Recorded, Submitted, Failed } at = At::Wanted;
        ID3D12Fence* fence = nullptr;
        uint64_t value = 0;
    };
    // Guarded by the stage's lock, as every call is.
    std::unique_ptr<Job> job_;
    std::atomic<bool> busy_{ false };
};

} // namespace MiraDx12
