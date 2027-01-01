#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include <memory>
#include <mutex>
#include <functional>

namespace PortApi {
struct DrawInfo;
struct ModDraw;
struct NamedSection;
}

struct CsTrig {
    std::wstring ns; // the section's namespace (the middle of fq)
    std::wstring fq; // their fq section name
    uint32_t hash; // the section's own `hash =`, their G->mTextureOverrideMap key
};

inline const unsigned kDx11SkeletonCbByteWidth = 16384;
inline const unsigned kDx11ObjectCbByteWidth = 1024;

struct PortHooks {
    std::function<void()> handling_skip;
    std::function<void(const std::wstring&, const std::wstring&)> cs_enter;
    std::function<void(const std::wstring&, const std::wstring&)> resource_ref;
    std::function<void(const std::wstring&, const std::wstring&)> run_cmd;
    std::function<void(const PortApi::ModDraw&)> draw;
    // Filled by PortRunSection before each draw: DrawInfo::srv_gen_at_entry of this section run.
    uint32_t srv_gen0 = 0;
    // The texture registers a section's `this =` wrote.
    struct ThisWrites {
        uint32_t gen[128]; // ps-tN's write generation then, 0 = none wrote it; of meaning once `any`
        bool any = false;
        // Nothing but `this =` wrote register r last, at generation `now`.
        bool Last(unsigned r, uint32_t now) const { return any && gen[r] && gen[r] == now; }
    } by_this;
};

// Filled from the presence tick, drained at the dispatch. Guarded by g_cs_trigs_mtx.
extern std::vector<CsTrig> g_cs_trigs;
extern std::mutex g_cs_trigs_mtx;
extern std::shared_ptr<const std::vector<CsTrig>> g_cs_trigs_snap;

// The section of a mod's component, without a name when it has none. To be used under the engine lock.
PortApi::NamedSection& PortComponentSection(
    int mod_id, int comp_index, const std::wstring& tail, const std::wstring& ns);
bool PortRunSection(PortApi::NamedSection& section, PortHooks& hk, PortApi::DrawInfo di, bool& skip_orig);
bool LogBudget(const char* tag, const std::wstring& ns, int limit);

inline thread_local bool t_trace_binds = false; // PortRunSection logs every command past its session budget
