#pragma once
// What the shape keys of a face do, on its way to the stage, which works out from it which of them show an expression
// (Mira/stage/expressions.h). It lies in two buffers that the game's shader reads, and says which vertices are moved;
// where these are at rest is in the mesh of the character who shows the result, which a later draw tells. Copied in the
// present pass's own list and read when its fence has passed, each face once.
#include "Mira/stage/faces.h"
#include <d3d12.h>
#include <wrl/client.h>
#include <atomic>
#include <functional>
#include <memory>
#include <vector>

struct VertexBind;

namespace MiraDx12 {

// Guarded by the stage's lock, as every call is.
class StageFace {
public:
    // A buffer as the shader sees it through a typed view.
    struct Keys {
        ID3D12Resource* res = nullptr;
        uint64_t va = 0;
        uint64_t bytes = 0;
        uint32_t size = 0; // of one number
    };
    // At a dispatch that writes to `result`. False: this is not what the stage expects, or there are enough already.
    bool Ask(uint64_t face, const mira::stage::FaceBlock& block, const void* result, const Keys& vertices, const Keys& moves);
    // Whether the character is looked for who shows this, and who it is.
    bool Seeks(const void* result) const;
    void Shown(const void* result, const VertexBind& positions, uint32_t offset, const mira::rig::Rig& rig);

    bool Busy() const { return busy_.load(std::memory_order_relaxed); }
    // On the thread that steps, once a frame: hands over what can be read, which `read` may do on any thread, and names
    // what came to nothing.
    void Poll(const std::function<void(uint64_t face, std::function<mira::stage::FaceShape()> read)>& done,
        const std::function<void(uint64_t face)>& lost);
    void Record(ID3D12Device* dev, ID3D12GraphicsCommandList* cl);
    void Submitted(ID3D12Fence* fence, uint64_t value);
    void NotSubmitted();

private:
    struct Stream {
        Microsoft::WRL::ComPtr<ID3D12Resource> res;
        uint64_t va = 0;
        uint64_t bytes = 0;
        uint64_t at = 0; // in the copy
    };
    struct Job {
        uint64_t face = 0;
        const void* result = nullptr;
        mira::stage::FaceSource keys;
        Stream vertices, moves, positions;
        std::vector<uint8_t> read; // the two, one after the other
        uint32_t last = 0; // the highest vertex that is moved
        Microsoft::WRL::ComPtr<ID3D12Resource> copy;
        enum class At : uint8_t { Wanted, Recorded, Submitted, Failed } at = At::Wanted;
        ID3D12Fence* fence = nullptr;
        uint64_t value = 0;
        unsigned age = 0; // frames without the character
    };
    static bool ReadKeys(Job& job, const uint8_t* data);

    std::vector<std::unique_ptr<Job>> jobs_;
    std::atomic<bool> busy_{ false };
};

} // namespace MiraDx12
