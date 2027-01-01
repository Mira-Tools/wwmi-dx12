// See stage_face.h.
#include "stage_face.h"
#include "mesh_reader.h"
#include "../core/d3d12_buffer.h"
#include "../hooks/command_list_registry.h"
#include "Mira/rig/rig.h"
#include <algorithm>
#include <cstring>

namespace MiraDx12 {

namespace {
constexpr uint64_t kMostBytes = 64ull << 20; // beyond it, it is not a face
constexpr size_t kMostJobs = 16; // the batches of several faces
constexpr unsigned kPatience = 300; // frames for the character to be drawn
} // namespace

bool StageFace::Ask(uint64_t face, const mira::stage::FaceBlock& block, const void* result, const Keys& vertices,
    const Keys& moves)
{
    if (jobs_.size() >= kMostJobs || !vertices.res || !moves.res) return false;
    // The shader has the first entry of the batch as a float, and the last place is their number.
    float from = 0;
    memcpy(&from, &block.rest[5], 4);
    const uint64_t end = (from >= 0 && from < 1e8f ? (uint64_t)from : 0) + block.places[127];
    auto job = std::make_unique<Job>();
    job->vertices.bytes = end * vertices.size;
    job->moves.bytes = end * 6 * moves.size;
    if (!block.places[127] || job->vertices.bytes > vertices.bytes || job->moves.bytes > moves.bytes) return false;
    job->face = face;
    job->result = result;
    job->keys.block = block;
    job->keys.vertexSize = vertices.size;
    job->keys.moveSize = moves.size;
    job->vertices.res = vertices.res;
    job->vertices.va = vertices.va;
    job->moves.res = moves.res;
    job->moves.va = moves.va;
    jobs_.push_back(std::move(job));
    busy_.store(true, std::memory_order_relaxed);
    return true;
}

bool StageFace::Seeks(const void* result) const
{
    return std::ranges::any_of(
        jobs_, [&](const auto& j) { return !j->read.empty() && !j->positions.res && j->result == result; });
}

void StageFace::Shown(const void* result, const VertexBind& positions, uint32_t offset, const mira::rig::Rig& rig)
{
    const int head = rig.find(mira::rig::role::head);
    if (head < 0 || !positions.res || !positions.va || positions.stride < offset + 12) return;
    for (const auto& j : jobs_) {
        if (j->read.empty() || j->positions.res || j->result != result) continue;
        j->positions.res = positions.res;
        j->positions.va = positions.va;
        j->positions.bytes = ((uint64_t)j->last + 1) * positions.stride;
        j->keys.positionStride = positions.stride;
        j->keys.positionOffset = offset;
        j->keys.right = rig.side();
        j->keys.front = rig.front();
        j->keys.head = rig.bones[(size_t)head].joint;
    }
}

void StageFace::Record(ID3D12Device* dev, ID3D12GraphicsCommandList* cl)
{
    if (!dev || !cl) return;
    for (const auto& j : jobs_) {
        if (j->at != Job::At::Wanted) continue;
        const bool first = j->read.empty();
        if (!first && !j->positions.res) continue;
        Stream* const streams[] = { first ? &j->vertices : &j->positions, first ? &j->moves : nullptr };
        uint64_t bytes = 0;
        for (Stream* const s : streams)
            if (s) {
                s->at = bytes;
                bytes += (s->bytes + 255) & ~255ull;
            }
        j->at = Job::At::Failed; // unless all of it goes well
        j->copy.Reset();
        if (!bytes || bytes > kMostBytes ||
            FAILED(CreateD3D12Buffer(dev, D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST, &j->copy)))
            continue;
        ReadCopy all = ReadCopy::Done;
        for (const Stream* const s : streams)
            if (s && all == ReadCopy::Done)
                all = CopyForReading(dev, cl, j->copy.Get(), s->at, s->res.Get(), s->va, s->bytes);
        j->at = all == ReadCopy::Done ? Job::At::Recorded : all == ReadCopy::Later ? Job::At::Wanted : Job::At::Failed;
    }
}

void StageFace::Submitted(ID3D12Fence* fence, uint64_t value)
{
    for (const auto& j : jobs_) {
        if (j->at != Job::At::Recorded) continue;
        j->at = Job::At::Submitted;
        j->fence = fence;
        j->value = value;
    }
}

void StageFace::NotSubmitted()
{
    for (const auto& j : jobs_)
        if (j->at == Job::At::Recorded) j->at = Job::At::Wanted;
}

bool StageFace::ReadKeys(Job& job, const uint8_t* data)
{
    job.read.assign(data + job.vertices.at, data + job.vertices.at + job.vertices.bytes);
    const uint32_t size = job.keys.vertexSize;
    for (uint64_t i = job.vertices.bytes / size - job.keys.block.places[127]; i < job.vertices.bytes / size; ++i) {
        uint32_t v = 0;
        memcpy(&v, job.read.data() + i * size, size);
        job.last = (std::max)(job.last, v);
    }
    job.read.insert(job.read.end(), data + job.moves.at, data + job.moves.at + job.moves.bytes);
    return job.last < 4000000;
}

void StageFace::Poll(const std::function<void(uint64_t face, std::function<mira::stage::FaceShape()> read)>& done,
    const std::function<void(uint64_t face)>& lost)
{
    std::erase_if(jobs_, [&](std::unique_ptr<Job>& j) {
        if (j->at == Job::At::Submitted && j->fence->GetCompletedValue() >= j->value) {
            void* data = nullptr;
            const bool mapped = SUCCEEDED(j->copy->Map(0, nullptr, &data)) && data;
            if (mapped && !j->read.empty()) {
                const uint64_t face = j->face;
                done(face, [job = std::shared_ptr<Job>(std::move(j)), data] {
                    mira::stage::FaceSource s = job->keys;
                    s.vertices = job->read.data();
                    s.vertexBytes = (size_t)job->vertices.bytes;
                    s.moves = job->read.data() + job->vertices.bytes;
                    s.moveBytes = (size_t)job->moves.bytes;
                    s.positions = static_cast<const uint8_t*>(data);
                    s.positionBytes = (size_t)job->positions.bytes;
                    return mira::stage::decode(s); // the copy goes with the job, mapped as it is
                });
                return true;
            }
            const bool ok = mapped && ReadKeys(*j, static_cast<const uint8_t*>(data));
            j->at = ok ? Job::At::Wanted : Job::At::Failed;
            j->copy.Reset();
        }
        if (j->at == Job::At::Wanted && !j->read.empty() && !j->positions.res && ++j->age > kPatience)
            j->at = Job::At::Failed;
        if (j->at != Job::At::Failed) return false;
        lost(j->face);
        return true;
    });
    busy_.store(!jobs_.empty(), std::memory_order_relaxed);
}

} // namespace MiraDx12
