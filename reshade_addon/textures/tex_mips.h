#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

// The smaller levels of a mod texture whose file has one alone (A56, tex_mips), made on the graphics card: the largest
// is copied as it is, each of the others is an average of it, of the light where the format is sRGB, encoded once
// (TexMips.hlsl). A little of it in each frame, as long as that takes the card. And the levels of such a texture from
// one on copied into a smaller one, which encodes nothing. TexReplace puts the results on screen.
class TexMips {
public:
    static constexpr UINT kMinSide = 256; // the short side below which a texture is a strip, a ramp or an icon
    static constexpr double kLeastDb = 30.0; // levels further than this from their averages are not wanted
    static bool Makes(DXGI_FORMAT f);
    // Of this format and size: whole blocks and large enough.
    static bool Makes(const D3D12_RESOURCE_DESC& rd);
    static UINT16 Levels(UINT64 width, UINT height); // down to one texel

    enum class State : uint8_t { Waiting, Made, Poor, Failed };
    struct Level { // of the source, from the second on
        UINT width, height;
        UINT blocks_x, blocks_y;
        UINT to, pitch; // in the buffer of blocks; no pitch: larger than the first that is wanted
        UINT light; // its first average
        UINT dst; // the level of the new texture it becomes
    };
    // One texture. Both stay alive, and the source at rest, until `value` has passed (Passed).
    struct Work {
        ID3D12Resource* src = nullptr; // at rest (COMMON), one level
        ID3D12Resource* dst = nullptr; // empty, with every level from the source's `first` on
        UINT first = 0;
        bool paused = false; // the source is not at rest now
        bool dropped = false; // not wanted any more
        State state = State::Waiting;
        uint64_t value = 0; // of the last list that uses either; 0 = none does
        double colour = 0; // dB, over the blocks of all levels that are not of one colour
        double alpha = 0;

        std::vector<Level> levels; // TexMips' from here on
        double channels = 3; // of colour
        size_t at = 0;
        UINT row = 0;
        bool begun = false;
    };
    struct Copy {
        ID3D12Resource* src; // at rest
        UINT from; // its level that becomes the first
        ID3D12Resource* dst; // empty; it says how many levels
    };

    void Prepare(ID3D12Device* dev); // the pipeline, on a thread of its own, once
    bool Ready() const { return ready_.load(std::memory_order_acquire); }
    bool Failed() const { return failed_.load(std::memory_order_acquire); }
    // Any thread, and best not the present one: the buffers for a source like this, which can take the driver a while.
    void Reserve(ID3D12Device* dev, const D3D12_RESOURCE_DESC& source);
    // Present thread from here on.
    void Add(std::shared_ptr<Work> work) { queue_.push_back(std::move(work)); }
    void Submit(ID3D12Device* dev, ID3D12CommandQueue* queue); // every frame: the next part of what was added
    uint64_t CopyLevels(ID3D12Device* dev, ID3D12CommandQueue* queue, const std::vector<Copy>& copies); // 0 = not done
    bool Passed(uint64_t value) const { return !value || (fence_ && fence_->GetCompletedValue() >= value); }
    void Tick(); // what the card is done with: the verdicts, and the memory of an idle while
    double CardMs() const { return card_ms_; } // all its work so far took the card this long
    uint64_t Blocks() const { return blocks_done_; }
    ~TexMips()
    {
        if (builder_.joinable()) builder_.detach();
    }

private:
    static constexpr UINT kSums = 32; // bytes of what the shader finds out about a texture
    static constexpr UINT kPerList = 8; // textures finished in one list
    struct InFlight {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> cl;
        Microsoft::WRL::ComPtr<ID3D12QueryHeap> stamps;
        Microsoft::WRL::ComPtr<ID3D12Resource> back; // kSums of each that it finishes, then its two time stamps
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> uses;
        std::vector<UINT> srv_slots;
        std::vector<std::shared_ptr<Work>> works;
        std::vector<std::shared_ptr<Work>> finished; // ... of them with this list
        double blocks = 0; // encoded; 0 = copies alone
        uint64_t value = 0;
    };
    struct Scratch {
        Microsoft::WRL::ComPtr<ID3D12Resource> res;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON; // in the list being recorded
        std::atomic<UINT64> bytes{ 0 };
        Microsoft::WRL::ComPtr<ID3D12Resource> next; // under reserve_mtx_: a larger one, made by Reserve
    };
    void Build(ID3D12Device* dev);
    bool Begin(ID3D12Device* dev, InFlight& f);
    bool Finish(ID3D12CommandQueue* queue, InFlight& f, bool any);
    static void Empty(InFlight& f);
    bool Open(ID3D12Device* dev, InFlight& f, Work& w); // its layout, and the buffers as large as it needs
    void Record(ID3D12Device* dev, InFlight& f, const std::shared_ptr<Work>& w, double& left);
    bool Grow(ID3D12Device* dev, InFlight& f, Scratch& s, UINT64 bytes);
    void Release(Scratch& s);
    static void Use(InFlight& f, Scratch& s, D3D12_RESOURCE_STATES as);
    void Judge(InFlight& f);

    std::atomic<bool> ready_{ false };
    std::atomic<bool> failed_{ false };
    std::once_flag started_;
    std::thread builder_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> rs_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso_; // for BC7
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pso_bc_; // ... BC1, BC3, BC4, BC5
    Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
    Microsoft::WRL::ComPtr<ID3D12Resource> zeros_;
    std::mutex reserve_mtx_;
    uint64_t fence_value_ = 0; // present thread from here down
    std::deque<std::shared_ptr<Work>> queue_; // one after the other: they share the buffers below
    Scratch blocks_;
    Scratch light_;
    Scratch sums_;
    std::vector<InFlight> in_flight_;
    std::vector<InFlight> spare_;
    double blocks_per_ms_ = 0; // as measured; 0 = not yet
    double ticks_per_ms_ = 0;
    double card_ms_ = 0;
    uint64_t blocks_done_ = 0;
    unsigned idle_ = 0; // frames without work
};
extern TexMips g_tex_mips;
