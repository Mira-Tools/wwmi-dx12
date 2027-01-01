// Hiding the Mods, unlike A1, keeps the add-on running: what the game binds and uploads is still written down, keys
// and the control channel are still read. The sections stay out by the engine's own switch (G->fix_enabled, tested
// where a section is about to run), the draw and dispatch hooks return early, and the texture stamps are taken out
// of the descriptor heaps here and put back from what was written down.
#include "mira_parts.h"
#include "engine/engine_frame.h"
#include "../addon/addon.h"
#include "../core/log.h"
#include "../hooks/descriptor_shadow.h"
#include "../hooks/stamp_ledger.h"
#include "../migoto/port_api.h"
#include "../textures/tex_identity.h"
#include "../textures/tex_place.h"
#include "../textures/tex_rules.h"
#include "../textures/tex_toggles.h"
#include <chrono>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace MiraDx12 {

namespace {
std::mutex g_mutex; // guards the two below
std::unordered_map<HeapKey, ID3D12Resource*, HeapKeyHash> g_slots; // the game's texture in each slot to come back to
std::unordered_set<uint64_t> g_textures; // by the slot they were last placed in (StampLedger)
bool g_again = false; // a stamp under way on another thread may have come after the first walk

void Hold(uint64_t res)
{
    std::lock_guard l(g_mutex);
    g_textures.insert(res);
}

void TakeOut()
{
    const auto t0 = std::chrono::steady_clock::now();
    const std::vector<std::pair<HeapKey, uint64_t>> stamped = g_stamps.StampedCpuOnlySlots();
    {
        std::lock_guard l(g_mutex);
        for (const auto& [key, res] : stamped) g_slots[key] = reinterpret_cast<ID3D12Resource*>(res);
    }
    const UnstampTally t = g_stamps.UnstampAll(Hold);
    if (g_again || t.recorded || t.cpu_only)
        logger::write("HIDE: the Mods are hidden -- %u stamped slot(s) given the game's texture back, and %u of %zu in "
                      "CPU-only heaps (%.2f ms)",
            t.recorded, t.cpu_only, t.cpu_only_stamped, logger::ms_since(t0));
}

void PutBack()
{
    const auto t0 = std::chrono::steady_clock::now();
    std::unordered_map<HeapKey, ID3D12Resource*, HeapKeyHash> slots;
    std::unordered_set<uint64_t> textures;
    {
        std::lock_guard l(g_mutex);
        slots.swap(g_slots);
        textures.swap(g_textures);
    }
    unsigned back = 0;
    for (const auto& [key, res] : slots) {
        ResInfo now;
        if (!g_descriptors.Find(key, now) || now.res != res || now.swapped) continue; // the game's in between
        back += g_tex_place.Swap(g_addon.d3d12_device, key.heap, key.offset, res);
    }
    for (const uint64_t res : textures) back += g_stamps.Restamp(res);
    g_tex_place.RetryMissed("the Mods are shown again");
    logger::write("HIDE: the Mods are shown again -- %u of %zu slot(s) hold a mod texture (%.2f ms)", back,
        slots.size() + textures.size(), logger::ms_since(t0));
}
} // namespace

bool NotePlaced(uint64_t heap, uint32_t slot, ID3D12Resource* res)
{
    if (!res || !heap || !g_tex_rules.Ready()) return false;
    bool candidate = false;
    g_tex_identity.HashAndHashable(reinterpret_cast<uint64_t>(res), g_tex_toggles.lineage, &candidate);
    if (!candidate) return false;
    g_stamps.NotePlacement(reinterpret_cast<uint64_t>(res), { heap, slot });
    std::lock_guard l(g_mutex);
    g_slots[{ heap, slot }] = res;
    return false;
}

void HideStep()
{
    const bool want = MiraPort::ModsHidden();
    if (want != Hidden()) {
        g_hidden.store(want);
        g_again = want;
        if (want)
            TakeOut();
        else
            PutBack();
    } else if (g_again) {
        g_again = false;
        TakeOut();
    }
}

} // namespace MiraDx12
