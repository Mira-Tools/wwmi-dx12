// See stage_mesh.h.
#include "stage_mesh.h"
#include "mesh_reader.h"
#include "../core/d3d12_buffer.h"
#include "../hooks/command_list_registry.h"
#include <algorithm>
#include <stdexcept>

namespace MiraDx12 {

namespace {
constexpr uint64_t kMostBytes = 64ull << 20; // a mesh beyond it is not a character

uint32_t IndexAt(const uint8_t* data, uint32_t bytes, uint64_t i)
{
    uint32_t v = 0;
    memcpy(&v, data + i * bytes, bytes);
    return v;
}
} // namespace

bool StageMesh::Ask(uint32_t mesh, const CmdState& drawn, const Mira::StageVertices& form,
    std::vector<mira::rig::Range> ranges)
{
    if (job_ || !form.usable || form.positionSlot >= 16 || form.skinSlot >= 16 || ranges.empty()) return false;
    auto job = std::make_unique<Job>();
    job->mesh = mesh;
    job->form = form;
    job->ranges = std::move(ranges);
    const auto take = [](Stream& s, const BoundBuffer& from, uint32_t stride) {
        s.res = from.res;
        s.va = from.va;
        s.stride = stride;
        return from.res && from.va && stride;
    };
    const VertexBind& positions = drawn.vb[form.positionSlot];
    const VertexBind& skin = drawn.vb[form.skinSlot];
    if (!take(job->indices, drawn.ib, drawn.ib.index_bytes ? drawn.ib.index_bytes : 2u) ||
        !take(job->positions, positions, positions.stride) || !take(job->skin, skin, skin.stride))
        return false;
    uint64_t end = 0;
    for (const mira::rig::Range& r : job->ranges) end = (std::max)(end, (uint64_t)r.first + r.count);
    job->indices.bytes = end * job->indices.stride;
    job_ = std::move(job);
    busy_.store(true, std::memory_order_relaxed);
    return true;
}

void StageMesh::Record(ID3D12Device* dev, ID3D12GraphicsCommandList* cl)
{
    if (!job_ || job_->at != Job::At::Wanted || !dev || !cl) return;
    const bool first = job_->read.empty();
    Stream* const streams[] = { first ? &job_->indices : &job_->positions, first ? nullptr : &job_->skin };
    uint64_t bytes = 0;
    for (Stream* const s : streams)
        if (s) {
            s->at = bytes;
            bytes += (s->bytes + 255) & ~255ull;
        }
    job_->at = Job::At::Failed; // unless all of it goes well
    if (!bytes || bytes > kMostBytes) return;
    job_->copy.Reset();
    if (FAILED(CreateD3D12Buffer(dev, D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST, &job_->copy)))
        return;
    for (const Stream* const s : streams)
        if (s) switch (CopyForReading(dev, cl, job_->copy.Get(), s->at, s->res.Get(), s->va, s->bytes)) {
            case ReadCopy::Later: job_->at = Job::At::Wanted; return; // the next frame tries again
            case ReadCopy::Never: return;
            default: break;
            }
    job_->at = Job::At::Recorded;
}

void StageMesh::Submitted(ID3D12Fence* fence, uint64_t value)
{
    if (!job_ || job_->at != Job::At::Recorded) return;
    job_->at = Job::At::Submitted;
    job_->fence = fence;
    job_->value = value;
}

void StageMesh::NotSubmitted()
{
    if (job_ && job_->at == Job::At::Recorded) job_->at = Job::At::Wanted;
}

bool StageMesh::Poll(uint32_t& mesh, std::function<mira::rig::Mesh()>& read)
{
    if (!job_ || job_->at == Job::At::Wanted || job_->at == Job::At::Recorded) return false;
    if (job_->at == Job::At::Submitted && job_->fence->GetCompletedValue() < job_->value) return false;
    void* data = nullptr;
    bool ok = job_->at == Job::At::Submitted && SUCCEEDED(job_->copy->Map(0, nullptr, &data)) && data;
    const auto* const bytes = static_cast<const uint8_t*>(data);
    if (ok && job_->read.empty()) {
        job_->read.assign(bytes, bytes + job_->indices.bytes);
        const D3D12_RANGE none{ 0, 0 };
        job_->copy->Unmap(0, &none);
        int64_t last = -1;
        for (const mira::rig::Range& r : job_->ranges)
            for (uint32_t i = 0; i < r.count; ++i)
                last = (std::max)(last, (int64_t)r.base + IndexAt(job_->read.data(), job_->indices.stride, (uint64_t)r.first + i));
        ok = last >= 0 && last < 4000000;
        for (Stream* const s : { &job_->positions, &job_->skin }) s->bytes = (uint64_t)(last + 1) * s->stride;
        if (ok) {
            job_->at = Job::At::Wanted;
            return false;
        }
    }
    mesh = job_->mesh;
    const std::shared_ptr<Job> done(std::move(job_));
    busy_.store(false, std::memory_order_relaxed);
    read = [done, ok, bytes]() -> mira::rig::Mesh {
        if (!ok) throw std::runtime_error("its vertices cannot be read back");
        mira::stage::Source s;
        s.indices = done->read.data();
        s.indexBytes = done->read.size();
        s.wide = done->indices.stride == 4;
        s.positions = bytes + done->positions.at;
        s.positionBytes = (size_t)done->positions.bytes;
        s.positionStride = done->positions.stride;
        s.positionOffset = done->form.positionOffset;
        s.skin = bytes + done->skin.at;
        s.skinBytes = (size_t)done->skin.bytes;
        s.skinStride = done->skin.stride;
        s.bones = done->form.bones;
        s.weights = done->form.weights;
        s.wideBones = done->form.wideBones;
        return mira::stage::decode(s); // the copy goes with the last reference to the job, mapped as it is
    };
    return true;
}

} // namespace MiraDx12
