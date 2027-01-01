// regex_patch.cpp -- OURS. See regex_patch.h.
#include "regex_patch.h"
#include "regex_view.h"
#include "rfx_dxil.h"
#include "decensor_rest.h"
#include "rfx_patch.h" // the registers RfxDxilSpec names
#include "../addon/addon.h"
#include "../addon/settings.h" // FollowWorkerPriority
#include "../core/fnv.h"
#include "../core/log.h"
#include "../mods/wwmi_runtime.h" // WwmiReadFile
#include "../build_stamp.h" // WWMI_RFX_SRC_HASH: a cached patch is reused only by the translator that wrote it

#include <windows.h>
#include <algorithm>
#include <cstring>
#include <utility>

RegexPatchStore g_regex_patch;
RegexPatchStore g_mask_patch{ RegexPatchStore::Kind::Mask };
RegexPatchStore g_star_patch{ RegexPatchStore::Kind::StarCoverage };

namespace {

struct CacheHdr {
    uint32_t magic;
    uint32_t version;
    uint64_t src_hash;
    uint32_t src_size;
    uint32_t code_size;
    uint32_t srv_count;
};
constexpr uint32_t kCacheMagic = 0x32584752; // RGX2: Texture2D and conditional discard

// Of the source these are made to, and of them alone with a 1.
uint64_t CacheKey(uint64_t src_hash, const std::vector<PortApi::ShaderRegexPatch>& patches)
{
    uint64_t h = src_hash;
    for (const auto& p : patches) {
        h = Fnv1a64(p.key_text.data(), p.key_text.size(), h);
        // Captures, insertion point and generated temps can change even for identical source text.
        h = Fnv1a64(&p.insert.at, sizeof p.insert.at, h);
        for (const auto& line : p.insert.decls) h = Fnv1a64(line.c_str(), line.size() + 1, h);
        for (const auto& line : p.insert.code) h = Fnv1a64(line.c_str(), line.size() + 1, h);
    }
    return h;
}

std::wstring CachePath(uint64_t key)
{
    wchar_t leaf[40];
    swprintf_s(leaf, L"\\%016llx.rgx", (unsigned long long)key);
    return g_addon.shader_cache_dir + leaf;
}

bool CacheLoad(
    uint64_t key, uint64_t src_hash, size_t src_size, std::vector<uint8_t>& code, std::vector<RegexDxilSrv>& srvs)
{
    if (g_addon.shader_cache_dir.empty()) return false;
    const std::vector<uint8_t> f = WwmiReadFile(CachePath(key).c_str());
    CacheHdr h;
    if (f.size() < sizeof h) return false;
    memcpy(&h, f.data(), sizeof h);
    const size_t srv_bytes = (size_t)h.srv_count * 2 * sizeof(uint32_t);
    if (h.magic != kCacheMagic || h.version != WWMI_RFX_SRC_HASH || h.src_hash != src_hash ||
        h.src_size != (uint32_t)src_size || !h.code_size || f.size() != sizeof h + srv_bytes + h.code_size)
        return false;
    srvs.resize(h.srv_count);
    for (uint32_t i = 0; i < h.srv_count; ++i) {
        uint32_t r[2] = {};
        memcpy(r, f.data() + sizeof h + i * sizeof r, sizeof r);
        srvs[i].declared = r[0];
        srvs[i].placed = r[1];
    }
    code.assign(f.begin() + sizeof h + srv_bytes, f.end());
    return true;
}

void CacheStore(uint64_t key, uint64_t src_hash, size_t src_size, const std::vector<uint8_t>& code,
    const std::vector<RegexDxilSrv>& srvs)
{
    if (g_addon.shader_cache_dir.empty()) return;
    CreateDirectoryW(g_addon.shader_cache_dir.c_str(), nullptr);
    const CacheHdr h{ kCacheMagic, WWMI_RFX_SRC_HASH, src_hash, (uint32_t)src_size, (uint32_t)code.size(),
        (uint32_t)srvs.size() };
    static_assert(sizeof(RegexDxilSrv) == 2 * sizeof(uint32_t)); // as CacheLoad reads them
    WwmiReplaceFile(CachePath(key),
        { { &h, sizeof h }, { srvs.data(), srvs.size() * sizeof(RegexDxilSrv) }, { code.data(), code.size() } });
}

} // namespace

void RegexPatchStore::Queue(uint64_t ps_hash, CodeBlob code, std::vector<PortApi::ShaderRegexPatch> patches,
    unsigned serial)
{
    if (!ps_hash || !code || code->empty() || patches.empty()) return;
    std::lock_guard<std::mutex> l(mutex_);
    if (stop_) return;
    if (serial != serial_) Reset(serial);
    // Planned before its Mod was switched off: once more after it.
    if (std::ranges::any_of(patches, [&](const auto& p) { return off_.contains(p.group); })) return;
    const uint64_t plan = CacheKey(1, patches);
    const auto [known, added] = planned_.try_emplace(ps_hash, plan);
    if (!added && std::exchange(known->second, plan) == plan) return;
    for (const PortApi::ShaderRegexPatch& p : patches) ++stats_[p.group].planned;
    Job j;
    j.hash = ps_hash;
    j.code = std::move(code);
    j.patches = std::move(patches);
    j.serial = serial;
    j.plan = plan;
    queue_.push_back(std::move(j));
    if (!thread_.t.joinable()) thread_.t = std::thread([this] { Run(); });
    wake_.notify_one();
}

CodeBlob RegexPatchStore::Patched(
    uint64_t ps_hash, uint8_t clear, std::vector<RegexDxilSrv>* srvs, uint64_t* code_hash,
    unsigned mask_slot, uint64_t src_pso)
{
    unsigned serial = 0;
    const auto state = PortApi::ShaderRegexWanted(&serial);
    if (kind_ == Kind::Global && (mask_slot || state != PortApi::ShaderRegexState::Yes)) return {};
    if (kind_ == Kind::Mask && (!mask_slot || mask_slot != PortApi::ShaderRegexMaskSlot())) return {};
    if (kind_ == Kind::StarCoverage && mask_slot != kStarBaseSlot) return {};
    std::lock_guard<std::mutex> l(mutex_);
    if (stop_) return {};
    if (serial != serial_) {
        if (!mask_slot) return {};
        Reset(serial);
    }
    if (mask_slot && !planned_.count(ps_hash)) {
        // The original clone owns pooled bytecode. Keep a reference, never a pointer into a dying PSO.
        Job j;
        j.code = g_pso_clones.PixelShader(src_pso);
        if (!j.code) return {};
        j.hash = ps_hash;
        j.mask_slot = mask_slot;
        j.serial = serial;
        planned_.emplace(ps_hash, 0);
        queue_.push_back(std::move(j));
        if (!thread_.t.joinable()) thread_.t = std::thread([this] { Run(); });
        wake_.notify_one();
        return {};
    }
    const auto it = results_.find(ps_hash);
    if (it == results_.end() || !it->second.code) return {};
    Result& r = it->second;
    if (srvs) *srvs = r.srvs;
    if (!clear) {
        if (code_hash) *code_hash = r.code_hash;
        return r.code;
    }
    Result::Cleared& cleared = r.cleared[clear - 1];
    if (code_hash) *code_hash = cleared.hash;
    if (!cleared.asked && !stop_) {
        cleared.asked = true;
        Job j;
        j.clear = clear;
        j.hash = ps_hash;
        j.code = r.code;
        j.srvs = r.srvs;
        j.serial = serial_;
        j.plan = planned_[ps_hash];
        queue_.push_back(std::move(j));
        wake_.notify_one();
    }
    return cleared.code;
}

bool RegexPatchStore::Planned(uint64_t ps_hash)
{
    std::lock_guard<std::mutex> l(mutex_);
    return planned_.count(ps_hash) != 0;
}

void RegexPatchStore::Forget()
{
    std::lock_guard<std::mutex> l(mutex_);
    Reset(0);
}

void RegexPatchStore::Reset(unsigned serial)
{
    queue_.clear();
    results_.clear();
    planned_.clear();
    parked_.clear();
    stats_.clear();
    serial_ = serial;
}

void RegexPatchStore::Switched(const std::unordered_set<std::wstring>& off)
{
    const auto any = [&](const std::vector<std::wstring>& groups) {
        return std::ranges::any_of(groups, [&](const std::wstring& g) { return off.contains(g); });
    };
    std::lock_guard<std::mutex> l(mutex_);
    off_ = off;
    for (auto it = results_.begin(); it != results_.end();) {
        if (!any(it->second.groups)) {
            ++it;
            continue;
        }
        const auto plan = planned_.find(it->first);
        if (plan != planned_.end()) {
            parked_.push_back({ it->first, plan->second, std::move(it->second) });
            planned_.erase(plan);
        }
        it = results_.erase(it);
    }
    std::erase_if(parked_, [&](Parked& p) {
        if (any(p.result.groups)) return false;
        // Another one that came back is newer, and the plans that are made next tell if either is right.
        if (results_.try_emplace(p.hash, std::move(p.result)).second) planned_[p.hash] = p.plan;
        return true;
    });
    // What is not built yet is asked for again, and so is a mask that no group had an answer for.
    std::erase_if(queue_, [&](const Job& j) {
        return std::ranges::any_of(j.patches, [&](const auto& p) { return off.contains(p.group); });
    });
    std::unordered_set<uint64_t> queued;
    for (const Job& j : queue_) queued.insert(j.hash);
    std::erase_if(planned_, [&](const auto& p) { return !results_.contains(p.first) && !queued.contains(p.first); });
}

void RegexPatchStore::Stop()
{
    {
        std::lock_guard<std::mutex> l(mutex_);
        stop_ = true;
    }
    wake_.notify_all();
    if (thread_.t.joinable()) thread_.t.join();
}

std::string RegexPatchStore::Report()
{
    std::lock_guard<std::mutex> l(mutex_);
    std::string s = "regexpatch: serial " + std::to_string(serial_) + ", " + std::to_string(queue_.size()) +
        " shader(s) queued, " + std::to_string(results_.size()) + " built";
    if (stats_.empty()) s += "; no code-changing group has planned a pixel shader";
    for (const auto& [group, st] : stats_) {
        s += "\n[";
        for (const wchar_t c : group) s += c < 0x80 ? (char)c : '?';
        s += "] planned " + std::to_string(st.planned) + ", patched " + std::to_string(st.patched) + " (" +
            std::to_string(st.cached) + " from the disk cache), failed " + std::to_string(st.failed);
        if (!st.first_failure.empty()) s += "\n    first failure: " + st.first_failure;
    }
    return s;
}

// Not switched off or planned otherwise since. Under mutex_.
bool RegexPatchStore::StillPlanned(const Job& job) const
{
    const auto it = planned_.find(job.hash);
    return it != planned_.end() && it->second == job.plan;
}

void RegexPatchStore::Build(Job& job)
{
    const std::vector<uint8_t>& src = *job.code;
    const uint64_t src_hash = Fnv1a64(src.data(), src.size());
    const uint64_t key = CacheKey(src_hash, job.patches);
    Result r;
    std::vector<uint8_t> code;
    bool cached = CacheLoad(key, src_hash, src.size(), code, r.srvs);
    std::string why;
    const PortApi::ShaderRegexPatch* failed = nullptr;
    if (!cached) {
        code = src;
        for (const PortApi::ShaderRegexPatch& p : job.patches) {
            RegexDxilResult out;
            if (!p.why.empty())
                why = "insert: " + p.why;
            else if (!RegexDxilApply(code.data(), code.size(), p.insert, r.srvs, out))
                why = out.why.empty() ? std::string("the translator gave no reason") : out.why;
            if (!why.empty()) {
                failed = &p;
                break;
            }
            code = std::move(out.code);
            r.srvs.insert(r.srvs.end(), out.srvs.begin(), out.srvs.end());
        }
        if (!failed) CacheStore(key, src_hash, src.size(), code, r.srvs);
    }
    if (!failed) {
        r.code_hash = Fnv1a64(code.data(), code.size(), 0xA702EADAE12AE84Bull);
        r.code = std::make_shared<const std::vector<uint8_t>>(std::move(code));
    }
    for (const PortApi::ShaderRegexPatch& p : job.patches) r.groups.push_back(p.group);
    std::lock_guard<std::mutex> l(mutex_);
    if (job.serial != serial_ || !StillPlanned(job)) return;
    for (const PortApi::ShaderRegexPatch& p : job.patches) {
        GroupStats& st = stats_[p.group];
        if (!failed) {
            ++st.patched;
            st.cached += cached ? 1 : 0;
            if (st.patched == 1)
                logger::write("SHADERREGEX-DX12 [%ls] patched ps %016llx%s (first shader)", p.group.c_str(),
                    (unsigned long long)job.hash, cached ? " from the disk cache" : "");
            continue;
        }
        if (&p != failed) continue;
        if (st.failed++ == 0) {
            char hash[20];
            snprintf(hash, sizeof hash, "%016llx", (unsigned long long)job.hash);
            st.first_failure = std::string("ps ") + hash + ": " + why;
            logger::write("SHADERREGEX-DX12 [%ls] not applied to ps %s: %s (first failure)", p.group.c_str(), hash,
                why.c_str());
        }
    }
    results_[job.hash] = std::move(r);
}

void RegexPatchStore::Decensor(Job& job)
{
    const std::vector<uint8_t>& src = *job.code;
    const uint64_t src_hash = Fnv1a64(src.data(), src.size());
    const uint64_t key = Fnv1a64("decensor", 8, src_hash) ^ (job.clear - 1) * 0x9E3779B97F4A7C15ull;
    std::vector<uint8_t> code;
    std::string why;
    if (!CacheLoad(key, src_hash, src.size(), code, job.srvs)) {
        const RfxDxilSpec spec{ kRfxGlowReg, kRfxCutoutReg, kRfxParamsReg, (job.clear & kClearCensor) != 0,
            (job.clear & kClearFade) != 0, false };
        RfxDxilResult out;
        if (RfxDxilPatch(src.data(), src.size(), spec, out)) {
            code = std::move(out.code);
            CacheStore(key, src_hash, src.size(), code, job.srvs);
        } else
            why = out.why;
    }
    if (code.empty())
        logger::write("SHADERREGEX-DX12 ps %016llx: patched, but not decensored (clear=%d) on top of it (%s); drawn "
                      "decensored without the patch while that is on",
            (unsigned long long)job.hash, (int)job.clear, why.c_str());
    std::lock_guard<std::mutex> l(mutex_);
    const auto it = results_.find(job.hash);
    if (job.serial != serial_ || !StillPlanned(job) || it == results_.end() || code.empty()) return;
    Result::Cleared& cleared = it->second.cleared[job.clear - 1];
    cleared.hash = Fnv1a64(code.data(), code.size(), 0x9B2CD86ADDA80C01ull);
    cleared.code = std::make_shared<const std::vector<uint8_t>>(std::move(code));
}

void RegexPatchStore::BuildMask(Job& job)
{
    std::string text, why;
    RegexView view;
    if (!RfxDxilInit((g_addon.cso_dir + L"\\dxc").c_str(), why)) {
        logger::write("SHADERREGEX-DX12: DXC unavailable: %s", why.c_str());
        return;
    }
    if (kind_ == Kind::StarCoverage) {
        // Match the real DXIL body in RegexDxilApply, not the declaration-only DX11 view.
        PortApi::ShaderRegexPatch patch;
        if (!PortApi::StarCoveragePlan(job.serial, patch)) return;
        patch.hash = job.hash;
        job.patches.push_back(std::move(patch));
    } else {
        if (!RfxDxilDisassemble(job.code->data(), job.code->size(), text, why) || !RegexViewBuild(text, view, why)) {
            logger::write("SHADERREGEX-DX12: mask ps %016llx declined: %s", (unsigned long long)job.hash, why.c_str());
            return;
        }
        const PortApi::ShaderRegexInput input{ job.hash, 'p', &view.text, &view.body };
        if (!PortApi::ShaderRegexPlan(&input, 1, job.serial, job.patches, job.mask_slot) || job.patches.empty()) return;
    }
    {
        std::lock_guard<std::mutex> l(mutex_);
        if (stop_ || serial_ != job.serial || !StillPlanned(job)) return;
        for (const auto& p : job.patches) ++stats_[p.group].planned;
    }
    Build(job);
}

void RegexPatchStore::Run()
{
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> l(mutex_);
            wake_.wait(l, [this] { return stop_ || !queue_.empty(); });
            if (stop_) return;
            job = std::move(queue_.front());
            queue_.pop_front();
        }
        FollowWorkerPriority();
        if (job.mask_slot)
            BuildMask(job);
        else if (job.patches.empty())
            Decensor(job);
        else
            Build(job);
    }
}
