// regex_patch.h -- OURS. Code-changing [ShaderRegex*] groups on DX12: each pixel shader the loaded groups patch
// (PortApi::ShaderRegexPlan) is translated into DXIL (regex_dxil.h) on a worker thread, kept on disk, and looked up
// by the port's draws over the game's pipeline. A shader one of its groups cannot be translated for is not patched.
#pragma once
#include "pso_clone.h"
#include "regex_dxil.h"
#include "../core/worker_thread.h"
#include "../migoto/port_api.h"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class RegexPatchStore {
public:
    enum class Kind { Global, Mask, StarCoverage };
    explicit RegexPatchStore(Kind kind = Kind::Global) : kind_(kind) {}
    // Patches for one shader, in order, for this parse.
    void Queue(uint64_t ps_hash, CodeBlob code, std::vector<PortApi::ShaderRegexPatch> patches, unsigned serial);
    // The patched pixel shader, or empty while pending, failed or not planned; `srvs` the t registers it added,
    // `code_hash` tells its code apart. `clear`: the same cleared of that too (ClearBits), built when first asked for;
    // empty when it cannot be, so that the cleared shader without the patch is drawn.
    CodeBlob Patched(uint64_t ps_hash, uint8_t clear, std::vector<RegexDxilSrv>* srvs, uint64_t* code_hash,
        unsigned mask_slot = 0, uint64_t src_pso = 0);
    // A patch is planned for this shader in the current parse, built or not.
    bool Planned(uint64_t ps_hash);
    void Forget(); // a new parse: every result and queued job goes
    // These groups, by their sections, belong to Mods that are switched off, and no others do. What is built for all
    // others stays, and what these had comes back with them.
    void Switched(const std::unordered_set<std::wstring>& off);
    void Stop();
    std::string Report(); // per group: shaders planned, patched, failed, the first failure

private:
    struct Job {
        uint64_t hash = 0;
        CodeBlob code;
        std::vector<PortApi::ShaderRegexPatch> patches; // empty: `code` is patched already, to be decensored
        std::vector<RegexDxilSrv> srvs; // ...with these registers
        unsigned serial = 0;
        uint64_t plan = 0; // as in planned_
        unsigned mask_slot = 0;
        uint8_t clear = 0; // ...of this
    };
    struct Result {
        CodeBlob code; // empty: failed
        uint64_t code_hash = 0;
        std::vector<RegexDxilSrv> srvs;
        std::vector<std::wstring> groups; // that changed it
        struct Cleared {
            bool asked = false;
            CodeBlob code; // empty: not built, or it cannot be
            uint64_t hash = 0;
        } cleared[3]; // by clear - 1
    };
    struct GroupStats {
        unsigned planned = 0;
        unsigned patched = 0;
        unsigned cached = 0;
        unsigned failed = 0;
        std::string first_failure;
    };
    void Reset(unsigned serial);
    bool StillPlanned(const Job& job) const;
    void Run();
    void BuildMask(Job& job);
    void Build(Job& job);
    void Decensor(Job& job);

    const Kind kind_;
    std::mutex mutex_; // everything below
    std::condition_variable wake_;
    std::deque<Job> queue_;
    std::unordered_map<uint64_t, Result> results_;
    std::unordered_map<uint64_t, uint64_t> planned_; // hash -> what the patches are; 0 for a mask
    struct Parked {
        uint64_t hash;
        uint64_t plan;
        Result result;
    };
    std::vector<Parked> parked_; // of groups that are switched off
    std::unordered_set<std::wstring> off_;
    std::map<std::wstring, GroupStats> stats_;
    unsigned serial_ = 0;
    bool stop_ = false;
    WorkerThread thread_;
};
extern RegexPatchStore g_regex_patch;
// A separate cache, on demand only. A mask never displaces a global patch on another draw of the same PS.
extern RegexPatchStore g_mask_patch;
extern RegexPatchStore g_star_patch;
