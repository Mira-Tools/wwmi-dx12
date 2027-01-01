// See mesh_reader.h.
#include "mesh_reader.h"
#include "../core/d3d12_barrier.h"
#include "../core/d3d12_buffer.h"
#include "../core/game_residency.h"
#include "../core/log.h"
#include "../hooks/resource_tracker.h"
#include <algorithm>
#include <cstring>

namespace MiraDx12 {

namespace {
constexpr uint64_t kMostBytes = 64ull << 20; // a mesh beyond it is not a character

uint32_t IndexAt(const uint8_t* data, uint32_t bytes, uint64_t i)
{
    if (bytes == 2) {
        uint16_t v;
        memcpy(&v, data + i * 2, 2);
        return v;
    }
    uint32_t v;
    memcpy(&v, data + i * 4, 4);
    return v;
}

bool Inside(ID3D12Resource* res, uint64_t va, uint64_t bytes)
{
    const uint64_t base = res->GetGPUVirtualAddress();
    return va >= base && va - base + bytes <= res->GetDesc().Width;
}
} // namespace

ReadCopy CopyForReading(ID3D12Device* dev, ID3D12GraphicsCommandList* cl, ID3D12Resource* to, uint64_t at,
    ID3D12Resource* from, uint64_t va, uint64_t bytes)
{
    if (!Inside(from, va, bytes)) return ReadCopy::Never;
    if (!g_game_residency.Keep(dev, from)) return ReadCopy::Later;
    const uint64_t offset = va - from->GetGPUVirtualAddress();
    const auto copy = [&] { cl->CopyBufferRegion(to, at, from, offset, bytes); };
    D3D12_HEAP_PROPERTIES heap{};
    D3D12_HEAP_FLAGS flags{};
    from->GetHeapProperties(&heap, &flags);
    D3D12_RESOURCE_STATES state{};
    if (heap.Type == D3D12_HEAP_TYPE_DEFAULT && CopySourceState(g_resources.StateOf(from), &state) &&
        !(state & D3D12_RESOURCE_STATE_COPY_SOURCE))
        CopyAsSource(cl, from, state, copy);
    else
        copy(); // an upload heap, or a buffer no barrier of the game named: COMMON, which a copy promotes
    return ReadCopy::Done;
}

void MeshReader::Reach(uint64_t mesh, const Indices& ib, uint32_t reach)
{
    Job job;
    job.mesh = mesh;
    job.indices = ib;
    job.reach = reach;
    Add(std::move(job));
}

void MeshReader::Bones(unsigned start, uint32_t hash, const Indices& ib, const Vertices& vb,
    std::span<const MiraPort::BlendIndices> blend, std::vector<MiraPort::Segment> segments, int32_t base_vertex)
{
    Job job;
    job.bones = true;
    job.start = start;
    job.hash = hash;
    job.indices = ib;
    job.vertices = vb;
    job.blend.assign(blend.begin(), blend.end());
    job.segments = std::move(segments);
    job.base_vertex = base_vertex;
    Add(std::move(job));
}

void MeshReader::Add(Job job)
{
    job.ib = job.indices.res;
    job.vb = job.vertices.res;
    std::lock_guard l(mutex_);
    jobs_.push_back(std::move(job));
    busy_.store(true, std::memory_order_relaxed);
}

MeshReader::Span MeshReader::Job::Copy() const
{
    if (!bones) return { indices.va, (uint64_t)reach * indices.bytes };
    if (used.empty()) {
        uint64_t end = 0;
        for (const MiraPort::Segment& s : segments) end = (std::max)(end, s.end());
        return { indices.va, end * indices.bytes };
    }
    return { vertices.va + (uint64_t)first_vertex * vertices.stride,
        ((uint64_t)last_vertex - first_vertex + 1) * vertices.stride };
}

// A copy that was submitted is of the mesh as it was. What is still to come: the vertices, whose range is not known
// before the indices are read.
bool MeshReader::Job::Needs(const Span& gone, bool copied) const
{
    if (!copied && Copy().Meets(gone)) return true;
    return !LastCopy() && gone.Meets({ vertices.va, 65536 });
}

void MeshReader::Record(ID3D12Device* dev, ID3D12GraphicsCommandList* cl)
{
    if (!Busy() || !cl || !dev || flight_ != Flight::None) return;
    std::lock_guard l(mutex_);
    if (jobs_.empty()) return;
    Job& job = jobs_.front();
    const Span span = job.Copy();
    ID3D12Resource* const from = job.used.empty() ? job.ib.Get() : job.vb.Get();
    if (job.lost || job.failed || !span.bytes || span.bytes > kMostBytes || !Inside(from, span.va, span.bytes)) {
        job.failed = true; // Poll answers it
        return;
    }
    if (readback_bytes_ < span.bytes) {
        Microsoft::WRL::ComPtr<ID3D12Resource> made;
        const uint64_t bytes = (span.bytes + 0xFFFF) & ~0xFFFFull;
        if (FAILED(CreateD3D12Buffer(
                dev, D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST, &made))) {
            job.failed = true;
            return;
        }
        readback_ = made;
        readback_bytes_ = bytes;
    }
    if (CopyForReading(dev, cl, readback_.Get(), 0, from, span.va, span.bytes) == ReadCopy::Done)
        flight_ = Flight::Recorded; // else the next frame tries again
}

void MeshReader::Submitted(ID3D12Fence* fence, uint64_t value)
{
    if (flight_ != Flight::Recorded) return;
    flight_ = Flight::Submitted;
    fence_ = fence;
    value_ = value;
    std::lock_guard l(mutex_);
    copied_ = true;
}

void MeshReader::NotSubmitted()
{
    if (flight_ == Flight::Recorded) flight_ = Flight::None;
}

void MeshReader::Forget(uint64_t va, uint64_t bytes)
{
    if (!Busy()) return;
    std::lock_guard l(mutex_);
    for (Job& job : jobs_) job.lost |= job.Needs({ va, bytes }, copied_ && &job == &jobs_.front());
}

void MeshReader::DropBones()
{
    if (!Busy()) return;
    std::lock_guard l(mutex_);
    // The one whose copy is under way goes with its fence.
    if (jobs_.empty()) return;
    jobs_.front().lost |= jobs_.front().bones;
    jobs_.erase(std::remove_if(jobs_.begin() + 1, jobs_.end(), [](const Job& job) { return job.bones; }), jobs_.end());
}

bool MeshReader::Read(Job& job, const uint8_t* data)
{
    const uint32_t width = job.indices.bytes;
    if (!job.bones) {
        uint32_t last = 0;
        for (uint32_t i = 0; i < job.reach; ++i) last = (std::max)(last, IndexAt(data, width, i));
        job.counts.assign(1, last + 1);
        return true;
    }
    if (job.used.empty()) {
        int64_t first = INT64_MAX;
        int64_t last = -1;
        for (const MiraPort::Segment& s : job.segments) {
            std::vector<uint32_t>& used = job.used.emplace_back(s.count);
            for (uint32_t i = 0; i < s.count; ++i) {
                const int64_t v = (int64_t)job.base_vertex + IndexAt(data, width, (uint64_t)s.first + i);
                first = (std::min)(first, v);
                last = (std::max)(last, v);
                used[i] = (uint32_t)v;
            }
        }
        job.failed = first < 0 || last < first || last > UINT32_MAX;
        job.first_vertex = (uint32_t)first;
        job.last_vertex = (uint32_t)last;
        return job.failed;
    }
    const uint32_t stride = job.vertices.stride;
    for (const std::vector<uint32_t>& used : job.used) {
        uint32_t last = 0;
        for (const uint32_t v : used) {
            const uint8_t* const vertex = data + (uint64_t)(v - job.first_vertex) * stride;
            for (const MiraPort::BlendIndices& b : job.blend)
                for (uint32_t k = 0; k < 4; ++k)
                    last = (std::max)(last, b.wide ? IndexAt(vertex + b.offset, 2, k) : vertex[b.offset + k]);
        }
        job.counts.push_back(last + 1);
    }
    return true;
}

void MeshReader::Poll()
{
    if (!Busy() || flight_ == Flight::Recorded) return;
    Job job;
    {
        std::lock_guard l(mutex_);
        if (jobs_.empty()) {
            busy_.store(false, std::memory_order_relaxed);
            readback_.Reset(); // the next mesh may be a game update away
            readback_bytes_ = 0;
            return;
        }
        if (flight_ == Flight::None && !jobs_.front().failed) return;
        if (flight_ == Flight::Submitted && fence_->GetCompletedValue() < value_) return;
        job = jobs_.front(); // it stays in the list for Forget
    }
    bool done = true;
    if (flight_ == Flight::Submitted) {
        flight_ = Flight::None;
        void* data = nullptr;
        const D3D12_RANGE range{ 0, (SIZE_T)job.Copy().bytes };
        if (!job.lost && SUCCEEDED(readback_->Map(0, &range, &data)) && data) {
            done = Read(job, static_cast<const uint8_t*>(data));
            const D3D12_RANGE none{ 0, 0 };
            readback_->Unmap(0, &none);
        } else {
            job.failed = true;
        }
    }
    {
        std::lock_guard l(mutex_);
        copied_ = false;
        job.lost |= jobs_.front().lost;
        if (!done && !job.lost) {
            jobs_.front() = std::move(job);
            return;
        }
        jobs_.pop_front();
    }
    const bool ok = !job.failed && !job.lost;
    if (!job.bones)
        on_reach(job.mesh, job.reach, ok ? job.counts.front() : 0);
    else
        on_bones(job.start, job.hash, ok ? job.counts : std::vector<uint32_t>(), job.lost);
}

} // namespace MiraDx12
