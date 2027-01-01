// Single Mods switched off and on without loading the scripts again (engine/pack_port.h, the engine's
// qaqr/docs/control.md, "pack"). The engine changes what its lists run. What the add-on found out about the scripts
// stays as it was built, for all Mods: here it is told which of them are there. What only Direct3D 12 has of a Mod goes
// with it, which are its textures in the game's descriptor heaps, its meshes in video memory and its changes to shaders.
#include "mira_parts.h"
#include "engine/pack_port.h"
#include "../addon/addon.h"
#include "../core/gpu_progress.h"
#include "../core/log.h"
#include "../hooks/descriptor_shadow.h"
#include "../hooks/stamp_ledger.h"
#include "../migoto/port_api.h"
#include "../migoto/selection_watch.h"
#include "../mods/mod_buffers.h"
#include "../mods/mod_set.h"
#include "../rabbitfx/regex_patch.h"
#include "../rabbitfx/regex_shaders.h"
#include "../textures/tex_defer.h"
#include "../textures/tex_identity.h"
#include "../textures/tex_place.h"
#include "../textures/tex_replace.h"
#include "../textures/tex_rules.h"
#include "../textures/tex_select.h"
#include <algorithm>
#include <chrono>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace MiraDx12 {

using MiraPort::Part;

namespace {
constexpr uint64_t kKeepMs = 10000; // a Mod that is switched off keeps its textures this long, for who wants it back
constexpr unsigned kAskEvery = 8; // frames
constexpr unsigned kGathered = 3; // steps with everything there: in the second one [Present] had a skeleton to work on

// All of it is the stepping thread's.
std::vector<Part> g_parts; // by folder, as of the last step
unsigned g_revision = 0;
unsigned g_load = ~0u; // of the scripts
unsigned g_regex = 0;
bool g_rehearses = false;
unsigned g_steps = 0; // of this rehearsal
unsigned g_complete = 0; // ... in a row in which nothing was missing
std::unordered_set<uint32_t> g_coming; // the texture rules of those that rehearse
std::unordered_map<HeapKey, uint64_t, HeapKeyHash> g_given; // slots in CPU-only heaps whose mod texture was taken out
uint64_t g_release_ms = 0; // 0 = nothing to let go of
// The texture rules of what was switched, and the work of the card whose shaders still read what was there before. Until
// that is done nothing changes in the heaps they read: the last picture would be half of the one and half of the other.
bool g_visible_due = false;
std::unordered_set<uint32_t> g_turned;
uint64_t g_shown = 0;

bool There(Part p)
{
    return p == Part::On || p == Part::Leaves;
}

// The slots that had a texture of a Mod before, besides the last one of each texture, which the ledger knows.
unsigned PutBack(const std::unordered_set<uint32_t>& rules)
{
    unsigned put = 0;
    for (auto it = g_given.begin(); it != g_given.end();) {
        const auto& [key, res] = *it;
        ResInfo now;
        if (!g_descriptors.Find(key, now) || reinterpret_cast<uint64_t>(now.res) != res || now.swapped) {
            it = g_given.erase(it);
            continue;
        }
        const uint32_t rule = g_tex_select.RuleHashFor(g_tex_identity.HashOf(res));
        const bool back =
            rules.contains(rule) && g_tex_place.Swap(g_addon.d3d12_device, key.heap, key.offset, now.res);
        if (!back && rules.contains(rule) && DiagOnce("PACKS-DECLINE", (int)rule))
            logger::info("PACKS: slot %u of %llx stays the game's -- %s", key.offset, (unsigned long long)key.heap,
                g_tex_place.Decline());
        put += back;
        it = back ? g_given.erase(it) : std::next(it);
    }
    return put;
}

void Follow(ModSet& set)
{
    const auto t0 = std::chrono::steady_clock::now();
    if (g_load != PortApi::LoadGeneration()) { // they are all others now, and what was stamped for the last ones is gone
        g_load = PortApi::LoadGeneration();
        g_parts.clear();
        g_given.clear();
        g_turned.clear();
        g_visible_due = false;
        g_regex = PortApi::ShaderRegexSwitches() - 1;
    }
    std::vector<Part> parts;
    std::unordered_set<uint32_t> turned;
    std::unordered_set<ID3D12Resource*> gone;
    g_coming.clear();
    size_t switched = 0;
    {
        const PortApi::EngineScope engine;
        const uint32_t count = MiraPort::PackCount();
        std::vector<bool> turns(count);
        std::vector<bool> comes(count);
        bool any_off = false;
        for (uint32_t i = 0; i < count; ++i) {
            parts.push_back(Mira::Packs::PartOf(i));
            turns[i] = There(parts[i]) != There(i < g_parts.size() ? g_parts[i] : Part::On);
            comes[i] = parts[i] == Part::Rehearses;
            switched += turns[i];
            any_off |= parts[i] == Part::Off;
        }
        if (switched) MiraPort::ForEachHashOf(turns, [&](uint32_t hash) { turned.insert(hash); });
        g_rehearses = std::ranges::find(parts, Part::Rehearses) != parts.end();
        if (g_rehearses) MiraPort::ForEachHashOf(comes, [&](uint32_t hash) { g_coming.insert(hash); });
        if (any_off) gone = MiraPort::TexturesOfPacksOff();
    }
    g_parts = parts;
    bool away = false;
    for (GeoMod& gm : set.mods.Units()) {
        const Part part = gm.pack < parts.size() ? parts[gm.pack] : Part::On;
        gm.part.store(part, std::memory_order_relaxed);
        away |= part == Part::Off || part == Part::Rehearses;
    }
    set.mods.SetAnyAway(away);
    MigotoPort::g_selection_watch.BumpInputs();
    g_steps = g_complete = 0;
    g_release_ms = gone.empty() ? 0 : GetTickCount64() + kKeepMs;

    if (const unsigned regex = PortApi::ShaderRegexSwitches(); regex != g_regex) {
        g_regex = regex;
        const std::unordered_set<std::wstring> off = PortApi::ShaderRegexGroupsOff();
        for (RegexPatchStore* const store : { &g_regex_patch, &g_mask_patch, &g_star_patch }) store->Switched(off);
        g_regex_shaders.Switched();
    }
    if (!switched || !g_tex_rules.Ready()) return;
    const auto& known = g_tex_rules.Now().hash_to_rule;
    std::erase_if(turned, [&](uint32_t hash) { return !known.contains(hash); });
    const auto back = g_stamps.UnstampThose(gone, false);
    for (const auto& [key, res] : back) g_given[key] = res;
    const unsigned stamped = g_tex_place.SelectAgainUnder(turned, false);
    const size_t given = g_given.size();
    const unsigned put = PutBack(turned);
    logger::write("PACKS: %zu Mod folder(s) switched off or on, with %zu texture rule(s) -- of the slots the game copies "
                  "from, %zu were given its texture back and %u of %zu have one of a Mod again, and so have %u textures "
                  "(%.2f ms)",
        switched, turned.size(), back.size(), put, given, stamped, logger::ms_since(t0));
    g_turned.merge(turned);
    g_shown = GpuStamp();
    g_visible_due = true;
}

// The slots that shaders read. The game fills most of them anew for every draw.
void FollowVisible()
{
    const auto t0 = std::chrono::steady_clock::now();
    const std::unordered_set<uint32_t> turned = std::exchange(g_turned, {});
    g_visible_due = false;
    std::unordered_set<ID3D12Resource*> gone;
    {
        const PortApi::EngineScope engine;
        gone = MiraPort::TexturesOfPacksOff();
    }
    const size_t back = g_stamps.UnstampThose(gone, true).size();
    const unsigned stamped = g_tex_place.SelectAgainUnder(turned, true);
    logger::write("PACKS: %zu slot(s) that shaders read were given the game's texture back, %u texture(s) have one of a "
                  "Mod in theirs (%.2f ms)",
        back, stamped, logger::ms_since(t0));
}

// Has what is about to come on loaded, and sees when it is.
void Rehearse(ModSet& set)
{
    if (g_steps++ % kAskEvery == 0 && g_tex_rules.Ready()) {
        const auto& known = g_tex_rules.Now().hash_to_rule;
        std::erase_if(g_coming, [&](uint32_t hash) { return !known.contains(hash); });
        if (const std::unordered_set<uint32_t> there = g_tex_place.RulesThere(g_coming); !there.empty())
            MiraPort::AskForTextures(there);
    }
    bool complete = !g_tex_defer.Loading();
    for (size_t i = 0; i < set.mods.Count(); ++i)
        if (set.mods.Rehearses((int)i) && set.mods.OnScreen((int)i))
            complete &= set.mods.At(i).buffers.load(std::memory_order_acquire) == ModBuffers::kIn;
    g_complete = complete ? g_complete + 1 : 0;
}

// The textures of Mods that are off go as those do that the texture budget lets go of: with the last frame that used
// them. They are loaded again when their Mod is asked for.
void Release()
{
    if (g_tex_replace.Busy()) return;
    g_release_ms = 0;
    std::unordered_set<ID3D12Resource*> gone;
    {
        const PortApi::EngineScope engine;
        gone = MiraPort::TexturesOfPacksOff();
    }
    std::vector<PortApi::LoadedTexture> all;
    PortApi::LoadedTexturesAll(all);
    std::vector<TexReplace::Order> orders;
    for (PortApi::LoadedTexture& t : all) {
        if (!gone.contains(t.dx12)) {
            t.res->Release();
            continue;
        }
        TexReplace::Order order{ std::move(t), 0, 0 };
        order.evict = true;
        orders.push_back(std::move(order));
    }
    if (orders.empty()) return;
    logger::write("PACKS: %zu texture(s) of switched off Mods let go of", orders.size());
    if (g_tex_replace.Start(orders)) return;
    for (TexReplace::Order& order : orders) order.was.res->Release();
}
} // namespace

void PacksStep()
{
    ModSet& set = CurrentSet();
    if (const unsigned now = MiraPort::PacksRevision(); now != g_revision || g_load != PortApi::LoadGeneration()) {
        g_revision = now;
        Follow(set);
    }
    if (g_visible_due && GpuPassed(g_shown)) FollowVisible();
    if (g_rehearses) Rehearse(set);
    if (g_release_ms && GetTickCount64() >= g_release_ms) Release();
}

} // namespace MiraDx12

bool MiraPort::PacksReady()
{
    return !MiraDx12::g_rehearses || MiraDx12::g_complete >= MiraDx12::kGathered;
}
