#include "tex_budget.h"
#include "tex_defer.h"
#include "tex_encode.h"
#include "tex_gc.h"
#include "tex_identity.h"
#include "tex_mips.h"
#include "../hooks/descriptor_shadow.h"
#include "../addon_common.h"
#include "../instrumentation/diag_gate.h"
#include "../addon/settings.h"
#include "tex_toggles.h"
#include "../core/utils.h"
#include "../core/d3d12_size.h"
#include "../core/dxgi_bc.h"
#include "../core/log.h"
#include "mod_texture_store.h"
#include <d3d11.h>
#include <algorithm>
#include <cstdio>
#include <cwctype>
#include <map>
#include <vector>
#include "../addon/addon.h"
#include "../mods/mod_registry.h"

TexBudget g_tex_budget;

namespace {
constexpr unsigned kMaxDown = 4;
constexpr auto kSettle = std::chrono::seconds(1);
constexpr auto kRecheck = std::chrono::seconds(30);
constexpr auto kMipsSettle = std::chrono::milliseconds(300); // after the last texture came in
constexpr auto kMipsRecheck = std::chrono::seconds(5); // while some wait for room or for being drawn
constexpr auto kMipsKept = std::chrono::seconds(10); // those of before a reload that nobody asks for since
constexpr uint64_t kMipsDrawnMs = 2000; // drawn this recently: on screen
constexpr uint64_t kMipsPass = 128 * kMiBytes; // what the textures of one pass may take, before those they replace go

uint64_t TextureBytes(UINT64 w, UINT h, unsigned mips, DXGI_FORMAT f)
{
    const uint32_t block = DxgiBcBlockBytes((uint32_t)f);
    const uint32_t px = DxgiPlainBytesPerPixel((uint32_t)f);
    uint64_t sum = 0;
    for (unsigned m = 0; m < mips; ++m) {
        sum += block ? ((w + 3) / 4) * ((h + 3) / 4) * block : w * h * (px ? px : 4);
        w = (std::max)(w / 2, (UINT64)1);
        h = (std::max)(h / 2, 1u);
    }
    return (sum + 0xFFFF) & ~0xFFFFull;
}

// The same with every smaller level.
uint64_t MippedBytes(UINT64 w, UINT h, DXGI_FORMAT f)
{
    return TextureBytes(w, h, TexMips::Levels(w, h), f);
}

// The mod textures that stand for textures of the game of one level, everywhere they do: a ramp or a mask that is read
// by number, which an average would change. Where the game's own has more, its sampler reads them too.
std::unordered_set<ID3D12Resource*> WhereTheGameHasOneLevel()
{
    std::unordered_map<ID3D12Resource*, bool> one;
    g_descriptors.ForEachStamped([&](uint64_t heap, uint64_t, bool, uint32_t offset, FlatHeapMap::Slot* slot) {
        ID3D12Resource* const mod = slot->swapped.load(std::memory_order_acquire);
        ResInfo game{};
        TexInfo info{};
        if (!mod || !g_descriptors.Find({ heap, offset }, game) ||
            !g_tex_identity.DimsOf(reinterpret_cast<uint64_t>(game.res), &info))
            return;
        const auto at = one.emplace(mod, true).first;
        at->second = at->second && info.mips == 1;
    });
    std::unordered_set<ID3D12Resource*> out;
    for (const auto& [mod, only] : one)
        if (only) out.insert(mod);
    return out;
}

std::wstring Lower(std::wstring s)
{
    for (wchar_t& c : s) c = towlower(c);
    return s;
}

// Every loaded ini's namespace (lower case) -> its mod, as the mod count names it (ModRegistry::Discover).
std::unordered_map<std::wstring, std::wstring> ModsOfNamespaces()
{
    std::unordered_map<std::wstring, std::wstring> mods;
    for (const DiscoveredMod& m : ModRegistry::Discover())
        for (const ModIni& i : m.inis) mods[Lower(i.ns)] = m.name;
    return mods;
}
} // namespace

#ifdef WWMI_DEBUG
std::string TexMemListing(const std::string& filter)
{
    const std::wstring want = Lower(Wide(filter));
    ID3D12Device* const dev = g_addon.d3d12_device;
    if (!dev) return "ERR no device";
    std::vector<PortApi::LoadedTexture> all;
    PortApi::LoadedTexturesAll(all);
    const std::unordered_map<std::wstring, std::wstring> mods_of_ns = ModsOfNamespaces();
    const uint64_t now = GetTickCount64();
    constexpr uint64_t kIdleMs = 60000;

    struct Row {
        std::wstring name;
        D3D12_RESOURCE_DESC rd{};
        uint64_t bytes = 0;
        uint64_t last = 0;
    };
    struct PerMod {
        unsigned textures = 0;
        uint64_t bytes = 0;
        unsigned idle = 0;
        uint64_t idle_bytes = 0;
        unsigned never = 0;
        uint64_t never_bytes = 0;
        std::vector<Row> rows;
    };
    std::map<std::wstring, PerMod> by_mod;
    uint64_t total = 0;
    for (PortApi::LoadedTexture& t : all) {
        const std::wstring ns = PortApi::NamespaceOfResource(t.load.fq_name);
        const auto it = mods_of_ns.find(Lower(ns));
        const std::wstring& mod = it != mods_of_ns.end() ? it->second : ns;
        Row r;
        r.name = t.load.fq_name;
        r.rd = t.dx12->GetDesc();
        r.bytes = D3D12AllocationBytes(dev, r.rd);
        r.last = g_mod_textures.LastUse(g_mod_textures.IndexOf(t.dx12));
        if (t.res) t.res->Release();
        PerMod& m = by_mod[mod];
        ++m.textures;
        m.bytes += r.bytes;
        total += r.bytes;
        if (!r.last) {
            ++m.never;
            m.never_bytes += r.bytes;
        } else if (r.last + kIdleMs <= now) {
            ++m.idle;
            m.idle_bytes += r.bytes;
        }
        if (!want.empty() && Lower(mod).find(want) != std::wstring::npos) m.rows.push_back(std::move(r));
    }

    std::vector<std::pair<const std::wstring*, PerMod*>> order;
    for (auto& [mod, m] : by_mod) order.push_back({ &mod, &m });
    std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.second->bytes > b.second->bytes; });
    char buf[512];
    std::string out;
    std::snprintf(buf, sizeof(buf), "%zu mod textures in %zu mods, %.1f MiB allocated\n", all.size(), by_mod.size(),
        total / kMiB);
    out += buf;
    out += "     MiB  textures | unseen > 60 s: n, MiB | never drawn: n, MiB | mod\n";
    for (const auto& [mod, m] : order) {
        std::snprintf(buf, sizeof(buf), "%8.1f  %8u | %5u %8.1f | %5u %8.1f | ", m->bytes / kMiB, m->textures, m->idle,
            m->idle_bytes / kMiB, m->never, m->never_bytes / kMiB);
        out += buf + Utf8(*mod) + "\n";
    }
    for (const auto& [mod, m] : order) {
        if (m->rows.empty()) continue;
        std::sort(m->rows.begin(), m->rows.end(), [](const Row& a, const Row& b) { return a.bytes > b.bytes; });
        out += "\n" + Utf8(*mod) + ":\n     MiB  size        mips  format  last use      texture\n";
        for (const Row& r : m->rows) {
            char used[32];
            if (r.last)
                std::snprintf(used, sizeof(used), "%7.0f s ago", (now - r.last) / 1000.0);
            else
                std::snprintf(used, sizeof(used), "        never");
            std::snprintf(buf, sizeof(buf), "%8.1f  %5llux%-5u %4u  %6u  %s  ", r.bytes / kMiB,
                (unsigned long long)r.rd.Width, r.rd.Height, (unsigned)r.rd.MipLevels, (unsigned)r.rd.Format, used);
            out += buf + Utf8(r.name) + "\n";
        }
    }
    return out;
}
#endif

bool TexBudget::Owns(const std::wstring& fq_name) const
{
    return lowered_.count(fq_name) || planned_.count(fq_name);
}

void TexBudget::Swapped(const std::wstring& fq_name, ID3D12Resource* now)
{
    g_tex_gc.Swapped(fq_name, now);
    const auto it = planned_.find(fq_name);
    if (it == planned_.end()) return;
    const Lowered& p = it->second;
    const bool mipped = now && p.stored.mips == 1 && now->GetDesc().MipLevels > 1;
    if (mipped && p.mipped) mips_made_.fetch_add(1, std::memory_order_relaxed);
    if (now && (p.level || mipped))
        lowered_[fq_name] = Lowered{ p.stored, p.level, now, mipped, now->GetDesc().Format };
    else
        lowered_.erase(fq_name);
    if (!now && p.level && p.stored.mips > p.level) {
        returning_[fq_name] = p;
        g_tex_defer.ReturnAt(fq_name, (unsigned)((std::max)(p.stored.width, (UINT64)p.stored.height) >> p.level));
    }
    planned_.erase(it);
}

void TexBudget::Kept(const std::wstring& fq_name)
{
    kept_.insert(fq_name);
}

void TexBudget::Held(const std::wstring& fq_name)
{
    g_tex_gc.Held(fq_name);
}

void TexBudget::NoMips(const PortApi::LoadedTexture& t, bool poor)
{
    if (poor && t.content)
        poor_.insert(t.content);
    else
        no_mips_.insert(t.load.fq_name);
}

void TexBudget::Ended()
{
    planned_.clear();
    CountMips();
}

void TexBudget::CountMips()
{
    Mips n{};
    for (const auto& [name, l] : lowered_) {
        if (!l.mipped) continue;
        const DXGI_FORMAT f = l.format;
        const uint64_t with = MippedBytes(l.stored.width >> l.level, l.stored.height >> l.level, f);
        ++n.now;
        n.extra += with - TextureBytes(l.stored.width >> l.level, l.stored.height >> l.level, 1, f);
        if (!l.level) continue;
        ++n.lowered;
        n.saved += MippedBytes(l.stored.width, l.stored.height, f) - with;
    }
    mips_now_.store(n.now, std::memory_order_relaxed);
    mips_lowered_.store(n.lowered, std::memory_order_relaxed);
    mips_extra_.store(n.extra, std::memory_order_relaxed);
    mips_saved_.store(n.saved, std::memory_order_relaxed);
}

TexBudget::Mips TexBudget::MipsNow() const
{
    return { mips_made_.load(std::memory_order_relaxed), mips_now_.load(std::memory_order_relaxed),
        mips_extra_.load(std::memory_order_relaxed), mips_lowered_.load(std::memory_order_relaxed),
        mips_saved_.load(std::memory_order_relaxed) };
}

bool TexBudget::Due(std::chrono::steady_clock::time_point now)
{
    const int step = g_settings.tex_mod_budget;
    if (step != step_) {
        step_ = step;
        step_moved_ = now;
        wanted_ = true;
    }
    const bool limited = TexBudgetMb(step) != 0;
    const bool collects = TexCollects(step);
    const unsigned loads = g_tex_defer.Loaded();
    if (g_settings.tex_mips != mips_) { // off: what was made goes again
        mips_ = mips_wanted_ = g_settings.tex_mips;
        mips_at_ = now;
        wanted_ = wanted_ || !mips_;
    }
    if (loads != loads_seen_) {
        loads_seen_ = loads;
        loads_moved_ = now;
        wanted_ = wanted_ || limited;
    }
    if (limited && now - last_fit_ >= kRecheck) wanted_ = true;
    if (now - step_moved_ < kSettle) return false;
    const bool collect = collects && g_tex_gc.Due();
    bool mips = false;
    if (mips_) {
        if (!g_tex_mips.Ready()) g_tex_mips.Prepare(g_addon.d3d12_device);
        if (const size_t described = g_mod_textures.Resources().size(); described != described_) {
            described_ = described;
            mips_wanted_ = true;
            mips_at_ = now + kMipsSettle;
        }
        mips = mips_wanted_ && now >= mips_at_ && g_tex_mips.Ready() && !g_tex_defer.Loading();
        // Nothing else gives way at Original, but what was made here is not the mods'.
        if (!collects && g_tex_gc.Tight() && mips_now_.load(std::memory_order_relaxed)) wanted_ = true;
    }
    only_mips_ = !collect && (!wanted_ || now - loads_moved_ < kSettle);
    if (only_mips_) return mips;
    if (collects && !g_tex_encoder.Ready() && !g_tex_encoder.Failed()) {
        g_tex_encoder.Prepare(g_addon.d3d12_device);
        return false;
    }
    wanted_ = false;
    return true;
}

struct TexBudget::Tex {
    PortApi::LoadedTexture t;
    D3D12_RESOURCE_DESC rd;
    Stored stored;
    unsigned now = 0;
    unsigned want = 0;
    unsigned here = 0; // ... by the budget of the mod being looked at
    unsigned most = 0; // the furthest down it may go
    bool fixed = false;
    bool several = false; // mods share it: the one whose budget leaves it the largest decides
    bool evict = false;
    bool mipped = false; // it has smaller levels that its file has not
    bool strip = false; // ... and gives them up

    uint64_t Plain(unsigned k) const // its bytes `k` levels down, as its file would have it there
    {
        if (fixed) return TextureBytes(rd.Width, rd.Height, rd.MipLevels, rd.Format) * rd.DepthOrArraySize;
        return TextureBytes(stored.width >> k, stored.height >> k, stored.mips > k ? stored.mips - k : 1u, rd.Format);
    }
    uint64_t Mipped(unsigned k) const { return MippedBytes(stored.width >> k, stored.height >> k, rd.Format); }
    uint64_t At(unsigned k) const { return mipped && !strip && !fixed ? Mipped(k) : Plain(k); }
};

// What is left over goes to the smaller levels of textures on screen whose files have none, largest first.
void TexBudget::MakeMips(std::vector<Tex>& texs, const std::vector<std::vector<size_t>>& mods_of,
    std::vector<uint64_t>& spare, std::vector<TexReplace::Order>& orders)
{
    const auto now = std::chrono::steady_clock::now();
    const uint64_t tick = GetTickCount64();
    bool waiting = false;
    std::vector<size_t> may;
    for (size_t i = 0; i < texs.size(); ++i) {
        const Tex& x = texs[i];
        if (x.mipped || x.fixed || !x.t.whole || x.stored.mips != 1 || !TexMips::Makes(x.rd) ||
            no_mips_.count(x.t.load.fq_name) || poor_.count(x.t.content))
            continue;
        if (g_mod_textures.LastUse(g_mod_textures.IndexOf(x.t.dx12)) + kMipsDrawnMs < tick)
            waiting = true;
        else
            may.push_back(i);
    }
    if (!may.empty()) {
        const std::unordered_set<ID3D12Resource*> one = WhereTheGameHasOneLevel();
        std::erase_if(may, [&](size_t i) { return one.count(texs[i].t.dx12) != 0; });
    }
    std::sort(may.begin(), may.end(), [&](size_t a, size_t b) {
        const uint64_t of_a = texs[a].Mipped(texs[a].now);
        const uint64_t of_b = texs[b].Mipped(texs[b].now);
        return of_a != of_b ? of_a > of_b : texs[a].t.load.fq_name < texs[b].t.load.fq_name;
    });
    const uint64_t room = g_tex_gc.RoomForMips();
    uint64_t taken = 0;
    bool more = false;
    for (const size_t i : may) {
        Tex& x = texs[i];
        const uint64_t with = x.Mipped(x.now);
        const uint64_t extra = with - x.Plain(x.now);
        if (!orders.empty() && taken + with > kMipsPass) {
            more = true;
            continue;
        }
        if (taken + with > room ||
            std::ranges::any_of(mods_of[i], [&](size_t m) { return !spare.empty() && spare[m] < extra; })) {
            waiting = true;
            continue;
        }
        taken += with;
        if (!spare.empty())
            for (const size_t m : mods_of[i]) spare[m] -= extra;
        planned_[x.t.load.fq_name] = Lowered{ x.stored, x.now, nullptr, true };
        // One that went down a level was encoded for it once, and is not a second time.
        const TexReplace::Mips from = x.now ? TexReplace::Mips::OfFile : TexReplace::Mips::OfThis;
        orders.push_back({ std::move(x.t), x.now, with, false, false, from });
        x.t.res = nullptr;
    }
    mips_wanted_ = more || waiting || !orders.empty();
    mips_at_ = more || !orders.empty() ? now : now + kMipsRecheck;
    if (!orders.empty())
        logger::write("TEXMIPS: %zu texture(s) of one level on screen get the smaller ones, %.0f MB with them, of %.0f MB "
                      "free for it",
            orders.size(), (double)taken / kMiB, (double)room / kMiB);
}

void TexBudget::Fit(bool only_mips)
{
    const int step = g_settings.tex_mod_budget;
    const uint64_t budget = (uint64_t)TexBudgetMb(step) << 20;
    if (!only_mips) last_fit_ = std::chrono::steady_clock::now();

    std::vector<PortApi::LoadedTexture> all;
    PortApi::LoadedTexturesAll(all);
    std::vector<Tex> texs;
    texs.reserve(all.size());
    const bool can_encode = !g_tex_encoder.Failed();
    for (PortApi::LoadedTexture& t : all) {
        Tex x{ std::move(t), {}, {} };
        x.rd = x.t.dx12->GetDesc();
        auto lo = lowered_.find(x.t.load.fq_name);
        if (lo != lowered_.end() &&
            (lo->second.now != x.t.dx12 || lo->second.mipped != (lo->second.stored.mips == 1 && x.rd.MipLevels > 1))) {
            lowered_.erase(lo);
            lo = lowered_.end();
        }
        if (lo != lowered_.end()) {
            x.stored = lo->second.stored;
            x.now = lo->second.level;
            x.mipped = lo->second.mipped;
            x.strip = x.mipped && (!g_settings.tex_mips || (!TexCollects(step) && g_tex_gc.Tight()));
        } else if (x.t.made && x.rd.MipLevels > 1) { // from before the inis were reloaded
            x.stored = { x.rd.Width, x.rd.Height, 1 };
            x.mipped = true;
            x.strip = !g_settings.tex_mips;
            lowered_[x.t.load.fq_name] = Lowered{ x.stored, 0, x.t.dx12, true, x.rd.Format };
        } else {
            x.stored = { x.rd.Width, x.rd.Height, x.rd.MipLevels };
            const auto back = returning_.find(x.t.load.fq_name);
            if (back != returning_.end()) {
                const Lowered& r = back->second;
                if (x.rd.Width == r.stored.width >> r.level && x.rd.Height == r.stored.height >> r.level) {
                    x.stored = r.stored;
                    x.now = r.level;
                    lowered_[x.t.load.fq_name] = Lowered{ r.stored, r.level, x.t.dx12 };
                }
                returning_.erase(back);
            }
        }
        x.fixed =
            g_tex_replace.HalfSize(x.t.load.fq_name) || x.rd.DepthOrArraySize != 1 || kept_.count(x.t.load.fq_name);
        const bool bc = DxgiIsBc((uint32_t)x.rd.Format);
        const bool encodable = can_encode && x.stored.mips == 1 && IsBc7(x.rd.Format);
        for (unsigned k = 1; !x.fixed && k <= kMaxDown; ++k) {
            const UINT64 w = x.stored.width >> k;
            const UINT h = x.stored.height >> k;
            if ((std::max)(w, (UINT64)h) < kTexMinSide || (bc && (w % 4 || h % 4))) break;
            if (x.stored.mips <= k && !encodable && !x.mipped) break;
            x.most = k;
        }
        x.want = x.now;
        texs.push_back(std::move(x));
    }

    if (mods_of_ns_.empty()) mods_of_ns_ = ModsOfNamespaces();
    std::vector<std::wstring> mods;
    std::unordered_map<std::wstring, size_t> mod_index;
    std::vector<std::vector<size_t>> members;
    std::vector<size_t> mod_of(texs.size()); // the first, of one that several mods share
    std::vector<std::vector<size_t>> mods_of(g_settings.tex_mips ? texs.size() : 0); // ... all of them
    for (size_t i = 0; i < texs.size(); ++i) {
        for (const std::wstring& ns : texs[i].t.namespaces) {
            const auto it = mods_of_ns_.find(Lower(ns));
            const std::wstring& mod = it != mods_of_ns_.end() ? it->second : ns;
            const auto at_mod = mod_index.emplace(Lower(mod), mods.size());
            if (at_mod.second) {
                mods.push_back(mod);
                members.emplace_back();
            }
            std::vector<size_t>& of = members[at_mod.first->second];
            if (!of.empty() && of.back() == i) continue; // from another ini of the same mod
            of.push_back(i);
            if (!mods_of.empty()) mods_of[i].push_back(at_mod.first->second);
            if (&ns == texs[i].t.namespaces.data())
                mod_of[i] = at_mod.first->second;
            else
                texs[i].several = true;
        }
    }

    std::vector<uint64_t> before(mods.size());
    std::vector<char> over(mods.size());
    unsigned mods_over = 0;
    for (Tex& x : texs)
        if (!x.fixed && !only_mips) x.want = kMaxDown;
    for (size_t m = 0; m < mods.size(); ++m) {
        uint64_t after = 0;
        for (size_t i : members[m]) before[m] += texs[i].mipped ? texs[i].Mipped(texs[i].now) : texs[i].Plain(texs[i].now);
        if (only_mips) continue;
        for (size_t i : members[m]) {
            Tex& x = texs[i];
            x.here = x.fixed ? x.now : 0;
            after += x.Plain(x.here); // no texture is made smaller for levels it got here
        }
        while (budget && after > budget) {
            Tex* pick = nullptr;
            for (size_t i : members[m]) {
                Tex& x = texs[i];
                if (x.fixed || x.here >= x.most) continue;
                if (pick && pick->several != x.several) {
                    if (pick->several) pick = &x; // what it saves is this mod's to decide
                } else if (!pick || x.Plain(x.here) > pick->Plain(pick->here) ||
                    (x.Plain(x.here) == pick->Plain(pick->here) && x.t.load.fq_name < pick->t.load.fq_name))
                    pick = &x;
            }
            if (!pick) break;
            after -= pick->Plain(pick->here) - pick->Plain(pick->here + 1);
            ++pick->here;
        }
        for (size_t i : members[m]) texs[i].want = (std::min)(texs[i].want, texs[i].here);
        if (budget && after > budget) {
            over[m] = 1;
            ++mods_over;
        }
    }

    std::vector<uint64_t> spare; // of each mod's budget, for levels its files do not have; empty = no such budget
    if (budget && !mods_of.empty())
        for (const std::vector<size_t>& of : members) {
            uint64_t used = 0;
            for (const size_t i : of) used += texs[i].Plain(texs[i].want);
            uint64_t& left = spare.emplace_back(budget > used ? budget - used : 0);
            for (const size_t i : of) {
                Tex& x = texs[i];
                if (!x.mipped || x.fixed || x.strip) continue;
                const uint64_t extra = x.Mipped(x.want) - x.Plain(x.want);
                x.strip = extra > left;
                if (!x.strip) left -= extra;
            }
        }

    if (TexCollects(step) && !only_mips) {
        std::vector<TexGc::Item> items;
        items.reserve(texs.size());
        for (size_t i = 0; i < texs.size(); ++i) {
            const Tex& x = texs[i];
            TexGc::Item it{ &x.t.load.fq_name, &mods[mod_of[i]], x.t.dx12, x.now, x.want, x.most, x.fixed, {} };
            it.mipped = x.mipped && !x.fixed;
            it.strip = x.strip;
            for (unsigned k = 0; k < TexGc::kLevels; ++k) {
                it.bytes[k] = it.mipped ? x.Mipped(k) : x.Plain(k);
                it.plain[k] = x.Plain(k);
            }
            items.push_back(it);
        }
        g_tex_gc.Decide(items);
        for (size_t i = 0; i < texs.size(); ++i) {
            texs[i].want = items[i].want;
            texs[i].evict = items[i].evict;
            texs[i].strip = items[i].strip;
        }
    }

    std::vector<TexReplace::Order> orders;
    unsigned mods_changed = 0;
    for (size_t m = 0; m < mods.size(); ++m) {
        uint64_t after = 0;
        unsigned from_mips = 0;
        unsigned encoded = 0;
        unsigned raised = 0;
        unsigned evicted = 0;
        unsigned cut = 0;
        for (size_t i : members[m]) {
            Tex& x = texs[i];
            if (mod_of[i] != m) { // ordered with the mod it is listed under
                if (!x.evict) after += x.At(x.want);
                continue;
            }
            if (x.evict) {
                ++evicted;
                planned_[x.t.load.fq_name] = Lowered{ x.stored, x.want, nullptr };
                orders.push_back({ std::move(x.t), 0, 0, true });
                x.t.res = nullptr;
                continue;
            }
            after += x.At(x.want);
            const bool strips = x.mipped && x.strip;
            if (x.fixed || (x.want == x.now && !strips)) continue;
            if (x.mipped && (x.want >= x.now || !strips)) {
                const bool up = x.want < x.now; // the larger levels are in the file alone: all are made again from it
                up ? ++raised : ++cut;
                planned_[x.t.load.fq_name] = Lowered{ x.stored, x.want, nullptr, up };
                orders.push_back({ std::move(x.t), up ? x.want : x.want - x.now, x.At(x.want), false, false,
                    up ? TexReplace::Mips::OfFile : TexReplace::Mips::Kept,
                    strips ? 1u : TexMips::Levels(x.stored.width >> x.want, x.stored.height >> x.want) });
                x.t.res = nullptr;
                continue;
            }
            const bool mipped = x.stored.mips > 1;
            const bool from_file = !mipped && x.want < x.now && x.want > 0;
            const UINT shift = !mipped && x.want > x.now ? x.want - x.now : from_file ? x.want : 0;
            if (!mipped && x.want > x.now)
                ++encoded;
            else if (x.want < x.now)
                ++raised;
            else
                ++from_mips;
            if (mipped)
                x.t.load.maxsize =
                    TexSideWithin(x.want ? (unsigned)((std::max)(x.stored.width, (UINT64)x.stored.height) >> x.want) : 0,
                        (unsigned)g_settings.tex_max_size);
            planned_[x.t.load.fq_name] = Lowered{ x.stored, x.want, nullptr };
            orders.push_back({ std::move(x.t), shift, x.At(x.want), false, from_file });
            x.t.res = nullptr;
        }
        if (!from_mips && !encoded && !raised && !evicted && !cut) continue;
        ++mods_changed;
        logger::write("TEXFIT %ls: %.0f -> %.0f MB of textures (budget %s): %u lowered from their mips, %u re-encoded, "
                      "%u cut to levels made before, %u raised, %u let go%s",
            mods[m].c_str(), (double)before[m] / kMiB, (double)after / kMiB, TexBudgetName(step), from_mips,
            encoded, cut, raised, evicted, over[m] ? " -- still over: nothing left to lower" : "");
    }
    const bool fits = orders.empty();
    if (fits && g_settings.tex_mips && g_tex_mips.Ready()) MakeMips(texs, mods_of, spare, orders);
    for (Tex& x : texs)
        if (x.t.res) x.t.res->Release();
    CountMips();
    if (orders.empty()) return;
    if (!fits)
        logger::write(
            "TEXFIT (budget %s): %zu texture(s) of %u mod(s) to swap, of %zu loaded in %zu mod(s); %u mod(s) stay over",
            TexBudgetName(step), orders.size(), mods_changed, texs.size(), mods.size(), mods_over);
    if (g_tex_replace.Start(orders)) return;
    for (TexReplace::Order& o : orders)
        if (o.was.res) o.was.res->Release();
    planned_.clear();
    wanted_ = true;
}

void TexBudget::Tick()
{
    g_tex_replace.SetClient(this);
    g_tex_gc.Tick();
    const unsigned gen = PortApi::LoadGeneration();
    if (gen != seen_gen_) { // a reload loads every texture at its stored size
        seen_gen_ = gen;
        lowered_.clear();
        returning_.clear();
        mods_of_ns_.clear();
        kept_.clear();
        no_mips_.clear();
        CountMips();
        kept_over_ = true;
        kept_until_ = std::chrono::steady_clock::now() + kMipsKept;
    }
    if (kept_over_ &&
        (g_tex_gc.Tight() || (std::chrono::steady_clock::now() > kept_until_ && !g_tex_defer.Loading()))) {
        kept_over_ = false;
        PortApi::ReleaseKeptTextures();
    }
    if (g_tex_replace.Busy() && (g_tex_gc.Tight() || !g_settings.tex_mips)) g_tex_replace.DropMips();
    if (!g_tex_replace.Busy() && Due(std::chrono::steady_clock::now())) Fit(only_mips_);
}
