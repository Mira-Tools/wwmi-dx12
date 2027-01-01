// tex_mips.cpp -- see tex_mips.h.
#include "tex_mips.h"
#include "../addon_common.h"
#include "../addon/addon.h"
#include "../addon/settings.h"
#include "../core/d3d12_buffer.h"
#include "../core/dxgi_bc.h"
#include "../core/log.h"
#include "../migoto/dx12_pipeline.h"
#include "../mods/wwmi_runtime.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <iterator>

TexMips g_tex_mips;

namespace {
enum class What : uint32_t { First, Average, Blocks }; // TexMips.hlsl's names, in its order
enum class Encoder : uint32_t { Bc7, Bc1, Bc3, Bc4, Bc5, None };
struct Constants {
    uint32_t what, format, srgb, unused, row, row_end, width, height, to, pitch, from, from_width, from_height, below;
};
constexpr UINT kLightBytes = 8; // an average: four half floats
constexpr UINT kRows = 8; // a group of the shader is this many rows of blocks
constexpr size_t kInFlight = 3; // lists the card may be behind with before no more is given to it
constexpr double kFirstBlocks = 16384; // in a frame, until it is known how fast the card is
constexpr double kMostBlocks = 1 << 20;
constexpr double kReadCost = 1.25; // a block made from the texture itself, which also makes averages
constexpr double kCopyCost = 1.0 / 32; // a block copied
constexpr unsigned kIdleFrames = 300; // without work before its buffers go

Encoder EncoderOf(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_BC7_UNORM_SRGB: return Encoder::Bc7;
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC1_UNORM_SRGB: return Encoder::Bc1;
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC3_UNORM_SRGB: return Encoder::Bc3;
    case DXGI_FORMAT_BC4_UNORM: return Encoder::Bc4;
    case DXGI_FORMAT_BC5_UNORM: return Encoder::Bc5;
    default: return Encoder::None;
    }
}

bool Srgb(DXGI_FORMAT f)
{
    return f == DXGI_FORMAT_BC7_UNORM_SRGB || f == DXGI_FORMAT_BC1_UNORM_SRGB || f == DXGI_FORMAT_BC3_UNORM_SRGB;
}

double Psnr(uint64_t sse, double samples)
{
    return sse && samples > 0 ? 10.0 * std::log10(255.0 * 255.0 * samples / (double)sse) : 99.0;
}

void Barrier(ID3D12GraphicsCommandList* cl, ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = { r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to };
    cl->ResourceBarrier(1, &b);
}

void Written(ID3D12GraphicsCommandList* cl)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    cl->ResourceBarrier(1, &b);
}

struct Need {
    UINT64 blocks; // of every level but the first, as they are copied into a texture
    UINT64 light; // the averages from the third level on
};
Need NeedOf(ID3D12Device* dev, D3D12_RESOURCE_DESC source)
{
    Need n{};
    source.MipLevels = TexMips::Levels(source.Width, source.Height);
    dev->GetCopyableFootprints(&source, 1, source.MipLevels - 1u, 0, nullptr, nullptr, nullptr, &n.blocks);
    for (UINT k = 2; k < source.MipLevels; ++k)
        n.light += (std::max)(source.Width >> k, (UINT64)1) * (std::max)(source.Height >> k, 1u) * kLightBytes;
    return n;
}

Microsoft::WRL::ComPtr<ID3D12Resource> MakeScratch(ID3D12Device* dev, UINT64 bytes)
{
    Microsoft::WRL::ComPtr<ID3D12Resource> r;
    if (FAILED(CreateD3D12Buffer(dev, D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COMMON, &r,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)))
        r.Reset();
    return r;
}

D3D12_TEXTURE_COPY_LOCATION LevelOf(ID3D12Resource* r, UINT level)
{
    D3D12_TEXTURE_COPY_LOCATION at{};
    at.pResource = r;
    at.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    at.SubresourceIndex = level;
    return at;
}
} // namespace

bool TexMips::Makes(DXGI_FORMAT f)
{
    return EncoderOf(f) != Encoder::None;
}

bool TexMips::Makes(const D3D12_RESOURCE_DESC& rd)
{
    return Makes(rd.Format) && rd.MipLevels == 1 && rd.DepthOrArraySize == 1 && !(rd.Width % 4) && !(rd.Height % 4) &&
        (std::min)(rd.Width, (UINT64)rd.Height) >= kMinSide;
}

UINT16 TexMips::Levels(UINT64 width, UINT height)
{
    UINT16 n = 1;
    for (UINT64 side = (std::max)(width, (UINT64)height); side > 1; side /= 2) ++n;
    return n;
}

void TexMips::Prepare(ID3D12Device* dev)
{
    if (!dev) return;
    std::call_once(started_, [this, dev] {
        dev->AddRef();
        builder_ = std::thread([this, dev] {
            Build(dev);
            dev->Release();
        });
    });
}

void TexMips::Build(ID3D12Device* dev)
{
    const auto t0 = std::chrono::steady_clock::now();
    const std::vector<uint8_t> cso = WwmiReadFile((g_addon.cso_dir + L"\\TexMips.cso").c_str());
    const std::vector<uint8_t> cso_bc = WwmiReadFile((g_addon.cso_dir + L"\\TexMipsBc.cso").c_str());
    D3D12_DESCRIPTOR_RANGE range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 1;
    D3D12_ROOT_PARAMETER rp[5] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp[0].Constants.Num32BitValues = sizeof(Constants) / 4;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[1].DescriptorTable = { 1, &range };
    for (UINT u = 0; u < 3; ++u) {
        rp[2 + u].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        rp[2 + u].Descriptor.ShaderRegister = u;
    }
    const D3D12_ROOT_SIGNATURE_DESC rsd{ (UINT)std::size(rp), rp };
    Microsoft::WRL::ComPtr<ID3DBlob> blob;
    Microsoft::WRL::ComPtr<ID3DBlob> errors;
    HRESULT hr = cso.empty() || cso_bc.empty()
        ? E_FAIL
        : D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors);
    if (SUCCEEDED(hr))
        hr = dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rs_));
    if (SUCCEEDED(hr)) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = rs_.Get();
        pd.CS = { cso.data(), cso.size() };
        hr = dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso_));
        pd.CS = { cso_bc.data(), cso_bc.size() };
        if (SUCCEEDED(hr)) hr = dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso_bc_));
    }
    if (SUCCEEDED(hr)) hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_));
    if (SUCCEEDED(hr))
        hr = CreateD3D12Buffer(dev, D3D12_HEAP_TYPE_UPLOAD, kSums, D3D12_RESOURCE_STATE_GENERIC_READ, &zeros_);
    if (FAILED(hr)) {
        logger::write("TEXMIPS: its shaders could not be made ready, hr=%08lX%s -- no texture gets smaller levels",
            (unsigned long)hr, cso.empty() || cso_bc.empty() ? " (TexMips.cso or TexMipsBc.cso is missing)" : "");
        failed_.store(true, std::memory_order_release);
        return;
    }
    logger::write("TEXMIPS: ready; its pipelines took %.0f ms to build",
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    ready_.store(true, std::memory_order_release);
}

bool TexMips::Begin(ID3D12Device* dev, InFlight& f)
{
    if (!spare_.empty()) {
        f = std::move(spare_.back());
        spare_.pop_back();
    }
    HRESULT hr = S_OK;
    if (!f.cl) {
        D3D12_QUERY_HEAP_DESC qd{};
        qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        qd.Count = 2;
        hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&f.alloc));
        if (SUCCEEDED(hr)) hr = dev->CreateQueryHeap(&qd, IID_PPV_ARGS(&f.stamps));
        if (SUCCEEDED(hr))
            hr = CreateD3D12Buffer(
                dev, D3D12_HEAP_TYPE_READBACK, kPerList * kSums + 16, D3D12_RESOURCE_STATE_COPY_DEST, &f.back);
        if (SUCCEEDED(hr))
            hr = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, f.alloc.Get(), nullptr, IID_PPV_ARGS(&f.cl));
    } else {
        hr = f.alloc->Reset();
        if (SUCCEEDED(hr)) hr = f.cl->Reset(f.alloc.Get(), nullptr);
    }
    if (SUCCEEDED(hr)) return true;
    logger::write("TEXMIPS: no command list to record on, hr=%08lX", (unsigned long)hr);
    f = InFlight{};
    return false;
}

bool TexMips::Finish(ID3D12CommandQueue* queue, InFlight& f, bool any)
{
    const bool closed = SUCCEEDED(f.cl->Close());
    if (!closed || !any) {
        // What a texture has recorded since it began is not there, if the card is told nothing of it.
        for (const auto& w : f.works) w->state = State::Failed;
        while (!queue_.empty() && queue_.front()->state != State::Waiting) queue_.pop_front();
        Empty(f);
        if (closed) spare_.push_back(std::move(f));
        return false;
    }
    ID3D12CommandList* const lists[] = { f.cl.Get() };
    queue->ExecuteCommandLists(1, lists);
    f.value = ++fence_value_;
    queue->Signal(fence_.Get(), f.value);
    for (const auto& w : f.works) w->value = f.value;
    in_flight_.push_back(std::move(f));
    return true;
}

void TexMips::Empty(InFlight& f)
{
    for (const UINT s : f.srv_slots) MigotoPort::ReleaseStagingDescriptor('t', s);
    f.srv_slots.clear();
    f.uses.clear();
    f.works.clear();
    f.finished.clear();
    f.blocks = 0;
}

void TexMips::Reserve(ID3D12Device* dev, const D3D12_RESOURCE_DESC& source)
{
    if (!dev) return;
    const Need need = NeedOf(dev, source);
    const auto reserve = [&](Scratch& s, UINT64 bytes) {
        if (s.bytes.load(std::memory_order_acquire) >= bytes) return;
        {
            std::lock_guard l(reserve_mtx_);
            if (s.next && s.next->GetDesc().Width >= bytes) return;
        }
        Microsoft::WRL::ComPtr<ID3D12Resource> made = MakeScratch(dev, bytes);
        std::lock_guard l(reserve_mtx_);
        s.next.Swap(made);
    };
    reserve(blocks_, need.blocks);
    reserve(light_, need.light);
}

void TexMips::Release(Scratch& s)
{
    s.res.Reset(); // the lists that use it hold it
    s.state = D3D12_RESOURCE_STATE_COMMON;
    s.bytes.store(0, std::memory_order_release);
    std::lock_guard l(reserve_mtx_);
    s.next.Reset();
}

bool TexMips::Grow(ID3D12Device* dev, InFlight& f, Scratch& s, UINT64 bytes)
{
    if (s.bytes.load(std::memory_order_relaxed) < bytes) {
        Microsoft::WRL::ComPtr<ID3D12Resource> made;
        {
            std::lock_guard l(reserve_mtx_);
            made.Swap(s.next);
        }
        if (!made || made->GetDesc().Width < bytes) made = MakeScratch(dev, bytes);
        Release(s);
        if (!made) return false;
        s.bytes.store(made->GetDesc().Width, std::memory_order_release);
        s.res = std::move(made);
    }
    f.uses.push_back(s.res);
    return true;
}

// A buffer is in COMMON at the start of every list and goes from there to its first use on its own.
void TexMips::Use(InFlight& f, Scratch& s, D3D12_RESOURCE_STATES as)
{
    if (s.state != as && s.state != D3D12_RESOURCE_STATE_COMMON) Barrier(f.cl.Get(), s.res.Get(), s.state, as);
    s.state = as;
}

bool TexMips::Open(ID3D12Device* dev, InFlight& f, Work& w)
{
    const D3D12_RESOURCE_DESC sd = w.src->GetDesc();
    const D3D12_RESOURCE_DESC dd = w.dst->GetDesc();
    const UINT n = Levels(sd.Width, sd.Height) - 1; // those below the first
    if (!Makes(sd) || dd.Format != sd.Format || w.first > n || dd.Width != sd.Width >> w.first ||
        dd.Height != sd.Height >> w.first || dd.MipLevels != n + 1 - w.first)
        return false;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> at(dd.MipLevels);
    const UINT skip = w.first ? 0 : 1; // the source's own, copied as it is
    dev->GetCopyableFootprints(&dd, skip, dd.MipLevels - skip, 0, at.data() + skip, nullptr, nullptr, nullptr);
    UINT light = 0;
    w.levels.clear();
    for (UINT k = 1; k <= n; ++k) {
        Level l{};
        l.width = (std::max)((UINT)(sd.Width >> k), 1u);
        l.height = (std::max)(sd.Height >> k, 1u);
        l.blocks_x = (l.width + 3) / 4;
        l.blocks_y = (l.height + 3) / 4;
        if (k >= w.first) {
            l.dst = k - w.first;
            l.to = (UINT)at[l.dst].Offset;
            l.pitch = at[l.dst].Footprint.RowPitch;
        }
        if (k > 1) { // the averages of the second level go straight into its blocks
            l.light = light;
            light += l.width * l.height;
        }
        w.levels.push_back(l);
    }
    w.at = 0;
    w.row = 0;
    w.channels = EncoderOf(sd.Format) == Encoder::Bc4 ? 1 : EncoderOf(sd.Format) == Encoder::Bc5 ? 2 : 3;
    const Need need = NeedOf(dev, sd);
    return Grow(dev, f, blocks_, need.blocks) && Grow(dev, f, light_, need.light) && Grow(dev, f, sums_, kSums);
}

// The next part of a texture, up to `left` blocks; the last one is followed by the copies into the new texture.
void TexMips::Record(ID3D12Device* dev, InFlight& f, const std::shared_ptr<Work>& work, double& left)
{
    Work& w = *work;
    ID3D12GraphicsCommandList* const cl = f.cl.Get();
    const D3D12_RESOURCE_DESC sd = w.src->GetDesc();
    const auto fail = [&] {
        w.state = State::Failed;
        queue_.pop_front();
    };
    if (!w.begun) {
        if (!Open(dev, f, w)) return fail();
        Use(f, sums_, D3D12_RESOURCE_STATE_COPY_DEST);
        cl->CopyBufferRegion(sums_.res.Get(), 0, zeros_.Get(), 0, kSums);
        w.begun = true;
    } else {
        for (const Scratch* const s : { &blocks_, &light_, &sums_ }) f.uses.push_back(s->res);
    }
    UINT slot = 0;
    const D3D12_CPU_DESCRIPTOR_HANDLE cpu = MigotoPort::AllocStagingDescriptor('t', &slot);
    if (!cpu.ptr) return fail();
    f.srv_slots.push_back(slot);
    dev->CreateShaderResourceView(w.src, nullptr, cpu);
    D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
    if (!MigotoPort::ShaderVisibleCopy(cpu, &gpu, nullptr, cl)) return fail();
    f.works.push_back(work);
    for (Scratch* const s : { &blocks_, &light_, &sums_ }) Use(f, *s, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    Written(cl); // by the list before, or for the texture before
    cl->SetComputeRootSignature(rs_.Get());
    cl->SetPipelineState(EncoderOf(sd.Format) == Encoder::Bc7 ? pso_.Get() : pso_bc_.Get());
    cl->SetComputeRootDescriptorTable(1, gpu);
    cl->SetComputeRootUnorderedAccessView(2, blocks_.res->GetGPUVirtualAddress());
    cl->SetComputeRootUnorderedAccessView(3, sums_.res->GetGPUVirtualAddress());
    cl->SetComputeRootUnorderedAccessView(4, light_.res->GetGPUVirtualAddress());
    const auto run = [&](const Constants& c, UINT across) {
        cl->SetComputeRoot32BitConstants(0, sizeof(Constants) / 4, &c, 0);
        cl->Dispatch((across + 7) / 8, (c.row_end - c.row + 7) / 8, 1);
    };

    for (; w.at < w.levels.size() && left > 0; ++w.at, w.row = 0) {
        const Level& l = w.levels[w.at];
        Constants c{};
        c.format = (uint32_t)EncoderOf(sd.Format);
        c.srgb = Srgb(sd.Format);
        c.width = l.width;
        c.height = l.height;
        c.to = l.to;
        c.pitch = l.pitch;
        if (!w.at) {
            c.what = (uint32_t)What::First;
            c.below = w.levels[1].light;
        } else {
            c.what = (uint32_t)What::Blocks;
            c.from = l.light;
            if (!w.row) {
                // Every average at once: from here on no pass waits for another.
                if (w.at == 1) {
                    for (size_t k = 2; k < w.levels.size(); ++k) {
                        const Level& above = w.levels[k - 1];
                        const Level& to = w.levels[k];
                        Constants a{};
                        a.what = (uint32_t)What::Average;
                        a.row_end = a.height = to.height;
                        a.width = to.width;
                        a.to = to.light;
                        a.from = above.light;
                        a.from_width = above.width;
                        a.from_height = above.height;
                        Written(cl);
                        run(a, to.width);
                    }
                    Written(cl);
                }
                if (!l.pitch) continue;
            }
        }
        const double cost = (w.at ? 1.0 : kReadCost) * l.blocks_x;
        const UINT most = (std::max)((UINT)(left / cost) / kRows, 1u) * kRows;
        c.row = w.row;
        c.row_end = w.row = (std::min)(w.row + most, l.blocks_y);
        run(c, l.blocks_x);
        const double did = cost * (c.row_end - c.row);
        left -= did;
        f.blocks += did;
        if (w.row < l.blocks_y) break;
    }
    if (w.at < w.levels.size()) return;

    Use(f, blocks_, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Use(f, sums_, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Barrier(cl, w.dst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!w.first) {
        const D3D12_TEXTURE_COPY_LOCATION from = LevelOf(w.src, 0);
        const D3D12_TEXTURE_COPY_LOCATION to = LevelOf(w.dst, 0);
        cl->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    }
    for (const Level& l : w.levels) {
        if (!l.pitch) continue;
        D3D12_TEXTURE_COPY_LOCATION from{};
        from.pResource = blocks_.res.Get();
        from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        from.PlacedFootprint.Offset = l.to;
        from.PlacedFootprint.Footprint = { sd.Format, l.blocks_x * 4, l.blocks_y * 4, 1, l.pitch };
        const D3D12_TEXTURE_COPY_LOCATION to = LevelOf(w.dst, l.dst);
        cl->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    }
    Barrier(cl, w.dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    const double copied = (double)(sd.Width * sd.Height) / 16 * kCopyCost;
    left -= copied;
    f.blocks += copied;
    cl->CopyBufferRegion(f.back.Get(), f.finished.size() * kSums, sums_.res.Get(), 0, kSums);
    f.finished.push_back(work);
    queue_.pop_front();
}

void TexMips::Submit(ID3D12Device* dev, ID3D12CommandQueue* queue)
{
    while (!queue_.empty() && queue_.front()->dropped) queue_.pop_front();
    if (queue_.empty()) {
        if (idle_ < kIdleFrames && ++idle_ == kIdleFrames)
            for (Scratch* const s : { &blocks_, &light_, &sums_ }) Release(*s);
        return;
    }
    idle_ = 0;
    if (!Ready() || !dev || !queue || queue_.front()->paused || in_flight_.size() >= kInFlight) return;
    if (!ticks_per_ms_) {
        UINT64 hz = 0;
        ticks_per_ms_ = SUCCEEDED(queue->GetTimestampFrequency(&hz)) && hz ? (double)hz / 1000 : 1;
    }
    InFlight f;
    if (!Begin(dev, f)) return;
    for (Scratch* const s : { &blocks_, &light_, &sums_ }) s->state = D3D12_RESOURCE_STATE_COMMON;
    f.cl->EndQuery(f.stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
    double left = blocks_per_ms_ > 0
        ? (std::clamp)(blocks_per_ms_ * g_settings.tex_mips_us / 1000, 64.0, kMostBlocks)
        : kFirstBlocks;
    while (left > 0 && !queue_.empty() && !queue_.front()->paused && f.finished.size() < kPerList) {
        if (queue_.front()->dropped)
            queue_.pop_front();
        else
            Record(dev, f, std::shared_ptr<Work>(queue_.front()), left);
    }
    f.cl->EndQuery(f.stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
    f.cl->ResolveQueryData(
        f.stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, f.back.Get(), kPerList * kSums);
    Finish(queue, f, f.blocks > 0);
}

uint64_t TexMips::CopyLevels(ID3D12Device* dev, ID3D12CommandQueue* queue, const std::vector<Copy>& copies)
{
    if (!Ready() || !dev || !queue || copies.empty()) return 0;
    InFlight f;
    if (!Begin(dev, f)) return 0;
    for (const Copy& c : copies) Barrier(f.cl.Get(), c.dst, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    for (const Copy& c : copies)
        for (UINT k = 0, n = c.dst->GetDesc().MipLevels; k < n; ++k) {
            const D3D12_TEXTURE_COPY_LOCATION from = LevelOf(c.src, c.from + k);
            const D3D12_TEXTURE_COPY_LOCATION to = LevelOf(c.dst, k);
            f.cl->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        }
    for (const Copy& c : copies) Barrier(f.cl.Get(), c.dst, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    return Finish(queue, f, true) ? fence_value_ : 0;
}

void TexMips::Judge(InFlight& f)
{
    const UINT64 stamps_at = kPerList * kSums;
    const D3D12_RANGE all{ 0, (SIZE_T)stamps_at + 16 };
    const D3D12_RANGE none{ 0, 0 };
    void* p = nullptr;
    if (FAILED(f.back->Map(0, &all, &p)) || !p) {
        for (const auto& w : f.finished) w->state = State::Failed;
        return;
    }
    const uint64_t* const stamps = reinterpret_cast<const uint64_t*>(static_cast<const uint8_t*>(p) + stamps_at);
    const double ms = stamps[1] > stamps[0] ? (double)(stamps[1] - stamps[0]) / ticks_per_ms_ : 0;
    card_ms_ += ms;
    blocks_done_ += (uint64_t)f.blocks;
    if (ms > 0.01 && f.blocks > 1000) {
        const double rate = f.blocks / ms;
        blocks_per_ms_ = blocks_per_ms_ > 0 ? blocks_per_ms_ * 0.7 + rate * 0.3 : rate;
    }
    for (size_t i = 0; i < f.finished.size(); ++i) {
        Work& w = *f.finished[i];
        const uint64_t* const sums = static_cast<const uint64_t*>(p) + i * kSums / 8;
        const double texels = 16.0 * (double)sums[2];
        w.colour = Psnr(sums[0], texels * w.channels);
        w.alpha = Psnr(sums[1], texels);
        w.state = (std::min)(w.colour, w.alpha) < kLeastDb ? State::Poor : State::Made;
    }
    f.back->Unmap(0, &none);
}

void TexMips::Tick()
{
    for (size_t i = 0; i < in_flight_.size();) {
        if (!Passed(in_flight_[i].value)) {
            ++i;
            continue;
        }
        InFlight f = std::move(in_flight_[i]);
        in_flight_.erase(in_flight_.begin() + (ptrdiff_t)i);
        if (f.blocks > 0) Judge(f);
        Empty(f);
        spare_.push_back(std::move(f));
    }
}
