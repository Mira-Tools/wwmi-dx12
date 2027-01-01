// A mod's file buffers loaded for the characters that are about, and let go after. See mod_buffers.h.
#include "mod_buffers.h"
#include "mod_set.h"
#include "../addon/settings.h"
#include "../core/log.h"
#include "../core/utils.h"
#include "../migoto/dx12_context_impl.h" // ReleaseShimObject
#include "../migoto/port_api.h"
#include "../textures/tex_gc.h"
#include <algorithm>
#include <memory>

ModBuffers g_mod_buffers;

namespace {
constexpr uint64_t kKeepBytes = 256 * kMiBytes; // of characters not on screen, kept for their return
constexpr uint64_t kUnseenMs = 20000; // gone this long before it counts as such
constexpr uint64_t kUnseenShortMs = 5000; // ... while mod textures are short of video memory
constexpr uint64_t kOffMs = 10000; // ... and how long what is switched off stays, for who switches it back at once
constexpr uint64_t kSweepMs = 1000;
constexpr uint64_t kFrameBytes = 24 * kMiBytes; // read and sent in one frame, the first unit whole at any size
} // namespace

bool ModBuffers::Ready(GeoMod& unit, int id)
{
    const uint8_t s = unit.buffers.load(std::memory_order_acquire);
    if (s == kIn) return true;
    uint8_t out = kOut;
    if (s == kOut && unit.buffers.compare_exchange_strong(out, kAsked, std::memory_order_acq_rel)) {
        std::lock_guard l(mutex_);
        asked_.push_back({ CurrentSet().id, id });
        any_.store(true, std::memory_order_release);
    }
    return false;
}

void ModBuffers::Read(Key key, const GeoMod& unit)
{
    Job job{ key, {} };
    for (const WwmiMod::Resource& r : unit.mod.resources)
        if (!r.filename.empty() && WwmiMod::IsBufferFile(r.filename)) job.files.push_back(r.filename);
    {
        std::lock_guard l(mutex_);
        if (stop_) return;
        jobs_.push_back(std::move(job));
        if (!thread_.t.joinable()) thread_.t = std::thread(&ModBuffers::Run, this);
    }
    cv_.notify_one();
}

// The files read once into the system's cache, so that the engine's own load finds them there.
void ModBuffers::Run()
{
    constexpr DWORD kChunk = 1u << 20;
    std::unique_ptr<uint8_t[]> chunk;
    for (;;) {
        Job job;
        {
            std::unique_lock l(mutex_);
            if (jobs_.empty()) chunk.reset();
            cv_.wait(l, [this] { return stop_ || !jobs_.empty(); });
            if (stop_) return;
            job = std::move(jobs_.front());
            jobs_.pop_front();
        }
        FollowWorkerPriority();
        if (!chunk) chunk = std::make_unique_for_overwrite<uint8_t[]>(kChunk);
        for (const std::wstring& file : job.files) {
            const HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
            if (h == INVALID_HANDLE_VALUE) continue; // the engine says so when it loads it
            DWORD got = 0;
            while (ReadFile(h, chunk.get(), kChunk, &got, nullptr) && got) {}
            CloseHandle(h);
        }
        std::lock_guard l(mutex_);
        read_.push_back(job.key);
        any_.store(true, std::memory_order_release);
    }
}

void ModBuffers::Load(GeoMod& unit, Key key, uint64_t now_ms)
{
    const auto t0 = std::chrono::steady_clock::now();
    const uint64_t bytes = WwmiMod::LoadResources(unit.mod, unit.held);
    unit.buffers.store(kSent, std::memory_order_release);
    loaded_.push_back({ key, bytes, now_ms });
    sent_.push_back(key);
    units_.fetch_add(1, std::memory_order_relaxed);
    bytes_.fetch_add(bytes, std::memory_order_relaxed);
    loads_.fetch_add(1, std::memory_order_relaxed);
    logger::report("MODBUF: unit #%d in: %zu buffers, %.1f MB, %.1f ms; %u units, %.0f MB in all", key.unit,
        unit.held.size(), (double)bytes / kMiB, logger::ms_since(t0), units_.load(), (double)bytes_.load() / kMiB);
}

void ModBuffers::Tick(uint64_t now_ms)
{
    ModSet& set = CurrentSet();
    if (any_.exchange(false, std::memory_order_acq_rel)) {
        std::vector<Key> asked;
        {
            std::lock_guard l(mutex_);
            asked.swap(asked_);
            ready_.insert(ready_.end(), read_.begin(), read_.end());
            read_.clear();
        }
        for (const Key k : asked) {
            if (k.set != set.id) continue; // of a set since replaced
            GeoMod& unit = set.mods.At((size_t)k.unit);
            if (g_settings.background_loading) {
                unit.buffers.store(kReading, std::memory_order_release);
                Read(k, unit);
            } else {
                ready_.push_back(k);
            }
        }
    }
    uint64_t sent = 0;
    while (!ready_.empty() && sent < kFrameBytes) {
        const Key k = ready_.front();
        ready_.pop_front();
        if (k.set != set.id) continue;
        GeoMod& unit = set.mods.At((size_t)k.unit);
        const uint8_t s = unit.buffers.load(std::memory_order_acquire);
        if (s == kSent || s == kIn) continue;
        const PortApi::EngineScope engine;
        const uint64_t before = bytes_.load(std::memory_order_relaxed);
        Load(unit, k, now_ms);
        sent += bytes_.load(std::memory_order_relaxed) - before;
    }
    if (now_ms - sweep_ms_ >= kSweepMs) {
        sweep_ms_ = now_ms;
        LetGo(now_ms);
    }
}

void ModBuffers::Submitted()
{
    if (sent_.empty()) return;
    ModSet& set = CurrentSet();
    for (const Key k : sent_)
        if (k.set == set.id) set.mods.At((size_t)k.unit).buffers.store(kIn, std::memory_order_release);
    sent_.clear();
}

void ModBuffers::LetGo(uint64_t now_ms)
{
    ModSet& set = CurrentSet();
    // Units of a set replaced since hold their buffers themselves, until the last list drawn with it has passed.
    std::erase_if(loaded_, [&](const Loaded& l) {
        if (l.key.set == set.id) return false;
        units_.fetch_sub(1, std::memory_order_relaxed);
        bytes_.fetch_sub(l.bytes, std::memory_order_relaxed);
        return true;
    });
    const bool tight = g_tex_gc.Tight();
    std::vector<size_t> unseen;
    uint64_t unseen_bytes = 0;
    uint64_t off_bytes = 0;
    for (size_t i = 0; i < loaded_.size(); ++i) {
        Loaded& l = loaded_[i];
        if (set.mods.Off(l.key.unit)) { // nothing draws it, so there is nothing to keep it for
            if (now_ms - l.seen_ms < kOffMs) continue;
            l.seen_ms = 0;
            unseen.push_back(i);
            unseen_bytes += l.bytes;
            off_bytes += l.bytes;
            continue;
        }
        if (set.mods.OnScreen(l.key.unit)) l.seen_ms = now_ms;
        if (now_ms - l.seen_ms < (tight ? kUnseenShortMs : kUnseenMs)) continue;
        unseen.push_back(i);
        unseen_bytes += l.bytes;
    }
    const uint64_t keep = (std::min)(tight ? 0 : kKeepBytes, unseen_bytes - off_bytes);
    if (unseen_bytes <= keep) return;
    std::sort(unseen.begin(), unseen.end(), [&](size_t a, size_t b) { return loaded_[a].seen_ms < loaded_[b].seen_ms; });
    std::vector<std::wstring> names;
    std::vector<PortApi::HeldBuffer> held;
    std::vector<char> gone(loaded_.size());
    unsigned units = 0;
    uint64_t bytes = 0;
    for (const size_t i : unseen) {
        if (unseen_bytes <= keep) break;
        const Loaded& l = loaded_[i];
        GeoMod& unit = set.mods.At((size_t)l.key.unit);
        unit.buffers.store(kOut, std::memory_order_release);
        for (PortApi::HeldBuffer& h : unit.held) {
            names.push_back(h.fq);
            held.push_back(std::move(h));
        }
        unit.held.clear();
        gone[i] = 1;
        unseen_bytes -= l.bytes;
        bytes += l.bytes;
        ++units;
    }
    size_t at = 0;
    std::erase_if(loaded_, [&](const Loaded&) { return gone[at++] != 0; });
    const auto t0 = std::chrono::steady_clock::now();
    const size_t freed = PortApi::EvictBuffers(names);
    for (const PortApi::HeldBuffer& h : held) MigotoPort::ReleaseShimObject(h.wrapper);
    units_.fetch_sub(units, std::memory_order_relaxed);
    bytes_.fetch_sub(bytes, std::memory_order_relaxed);
    let_go_.fetch_add(units, std::memory_order_relaxed);
    logger::report("MODBUF: let go of %u units not on screen, %zu of %zu buffers, %.1f MB, %.1f ms%s; %u units, %.0f MB stay",
        units, freed, names.size(), (double)bytes / kMiB, logger::ms_since(t0),
        tight ? " (video memory short)" : "", units_.load(), (double)bytes_.load() / kMiB);
}

void ModBuffers::CarryOver(ModSet& next, ModSet* prev)
{
    if (!prev) return;
    const uint64_t now = GetTickCount64();
    const PortApi::EngineScope engine;
    for (size_t i = 0; i < prev->mods.Count(); ++i) {
        const GeoMod& was = prev->mods.At(i);
        if (!prev->mods.OnScreen((int)i) || was.buffers.load(std::memory_order_acquire) != kIn) continue;
        const int id = next.mods.IdOfNsHash(was.ns_hash);
        if (id >= 0) Load(next.mods.At((size_t)id), { next.id, id }, now);
    }
}

ModBuffers::Totals ModBuffers::Now() const
{
    return { units_.load(std::memory_order_relaxed), bytes_.load(std::memory_order_relaxed),
        loads_.load(std::memory_order_relaxed), let_go_.load(std::memory_order_relaxed) };
}

void ModBuffers::Stop()
{
    {
        std::lock_guard l(mutex_);
        stop_ = true;
        jobs_.clear();
    }
    cv_.notify_all();
    if (thread_.t.joinable()) thread_.t.join();
}
