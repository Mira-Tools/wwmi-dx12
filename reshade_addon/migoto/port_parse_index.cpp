// port_api: what their parser built, indexed once per parse and answered without the engine lock.
#include "port_api_internal.h"
#include "globals.h"
#include "IniHandler.h"
#include "CommandList.h"
#include "ResourceHash.h"
#include "HackerDevice.h"
#include "ShaderRegex.h"
#include "command_observer.h"
#include "Mira/KnownCast.h"
#include "port_ini.h"
#include "../core/log.h"
#include "../mira/engine/match_port.h"
#include "Mira/Scripts.h"
#include "regex_fit.h"
#include "dx11_text.h"
#include <optional>
#include <charconv>
#include "regex_replace_fit.h"
#include "../core/fold_case.h"

#include <algorithm>
#include <bit>
#include <atomic>
#include <cfloat>
#include <cstdio>
#include <cwctype>
#include <fstream>
#include <iterator>
#include <mutex>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace PortApi {

// A reader pins the current immutable index until it sees another version. Stable draws
// need only one atomic load. Old parses and per-shader link snapshots can be reclaimed.
template<class T> class ParseIndex {
    std::atomic<uint64_t> version_{ 0 };
    std::atomic<std::shared_ptr<const T>> current_;

public:
    uint64_t Version() const { return version_.load(std::memory_order_acquire); }
    void Publish(std::shared_ptr<const T> value)
    {
        current_.store(std::move(value), std::memory_order_release);
        version_.fetch_add(1, std::memory_order_release);
    }
    const T* Get() const
    {
        // There is one published index of each type. No address is used as a cache key.
        thread_local uint64_t seen = 0;
        thread_local std::shared_ptr<const T> pin;
        const auto version = Version();
        if (seen != version) {
            pin = current_.load(std::memory_order_acquire);
            seen = version;
        }
        return pin.get();
    }
};

static ParseIndex<std::unordered_set<uint64_t>> g_override_hashes;
static void RebuildOverrideHashes()
{
    auto s = std::make_shared<std::unordered_set<uint64_t>>();
    s->reserve(G->mShaderOverrideMap.size());
    for (const auto& kv : G->mShaderOverrideMap) s->insert(kv.first);
    g_override_hashes.Publish(s);
    logger::write("PORT: shader-override hash set rebuilt: %zu entries", s->size());
}
bool OverrideHashKnown(uint64_t h)
{
    const auto* s = g_override_hashes.Get();
    return s && s->find(h) != s->end();
}
uint64_t OverrideHashesVersion()
{
    return g_override_hashes.Version();
}

enum : uint8_t { kSkOther = 0, kSkLoaderCb, kSkMultiplierCb, kSkOffsets, kSkScale };

struct SkNsLess { // THEIR relation (IniHandler.cpp WStringInsensitiveLess), not a towlower of our own
    bool operator()(const std::wstring& a, const std::wstring& b) const { return _wcsicmp(a.c_str(), b.c_str()) < 0; }
};

struct SkIndex {
    static const uint32_t kNoNs = 0xFFFFFFFFu;
    struct Row {
        unsigned hash;
        uint32_t ns_id; // index into `ns`; kNoNs for a section with no namespace
    };
    std::vector<std::wstring> ns;
    std::map<std::wstring, uint32_t, SkNsLess> ns_by_name;
    std::vector<Row> rows;
    std::unordered_map<unsigned, std::vector<uint32_t>> by_hash; // hash -> row indices
    std::unordered_set<unsigned> callback_hashes;
    std::unordered_map<uint32_t, std::vector<ShapeKeySet>> sets_by_ns; // ns_id -> one per callback hash
    // The hashes alone, each at its own place or right behind, as a draw asks for several that most often are none of
    // these. Two to four places for each; 0 = free.
    std::vector<unsigned> named;
    bool names_zero = false;

    void FillNamed()
    {
        named.assign(std::bit_ceil(by_hash.size() * 2 + 2), 0);
        for (const auto& [hash, in] : by_hash) {
            names_zero |= !hash;
            if (hash) named[PlaceOf(hash)] = hash;
        }
    }
    bool Names(unsigned hash) const { return hash ? named[PlaceOf(hash)] == hash : names_zero; }
    size_t PlaceOf(unsigned hash) const
    {
        size_t i = hash * 0x9E3779B1u >> 7;
        while (named[i &= named.size() - 1] && named[i] != hash) ++i;
        return i;
    }
    uint32_t FindNs(const wchar_t* want) const
    {
        auto it = ns_by_name.find(want);
        return (it == ns_by_name.end()) ? kNoNs : it->second;
    }
    uint32_t InternNs(const std::wstring& n)
    {
        auto it = ns_by_name.find(n);
        if (it != ns_by_name.end()) return it->second;
        ns.push_back(n);
        const uint32_t id = (uint32_t)ns.size() - 1;
        ns_by_name.emplace(n, id);
        return id;
    }
};
static ParseIndex<SkIndex> g_sk_index;

static uint8_t SkClassifyLeaf(const std::wstring& leaf, std::wstring* rest)
{
    static const struct {
        const wchar_t* name;
        uint8_t kind;
    } kLeaves[] = {
        { L"ShapeKeyLoaderCallback", kSkLoaderCb },
        { L"ShapeKeyMultiplierCallback", kSkMultiplierCb },
        { L"ShapeKeyOffsets", kSkOffsets },
        { L"ShapeKeyScale", kSkScale },
    };
    for (const auto& l : kLeaves) {
        const size_t n = wcslen(l.name);
        for (size_t at = 0; at + n <= leaf.size(); ++at) {
            if (_wcsnicmp(leaf.c_str() + at, l.name, n) != 0) continue;
            *rest = leaf.substr(0, at) + leaf.substr(at + n);
            return l.kind;
        }
    }
    return kSkOther;
}

static void RebuildShapeKeyIndex()
{
    struct SkNamed {
        uint32_t ns_id;
        std::wstring rest;
        unsigned hash;
    };
    std::vector<SkNamed> callbacks;
    std::vector<SkNamed> scales;
    auto ix = std::make_shared<SkIndex>();
    for (auto& kv : G->mTextureOverrideMap) {
        for (TextureOverride& to : kv.second) {
            SkIndex::Row r;
            r.hash = kv.first;
            r.ns_id = SkIndex::kNoNs;
            std::wstring nsw;
            if (get_section_namespace(to.ini_section.c_str(), &nsw) && !nsw.empty()) r.ns_id = ix->InternNs(nsw);
            const size_t bs = to.ini_section.find_last_of(L'\\');
            const std::wstring leaf = (bs == std::wstring::npos) ? to.ini_section : to.ini_section.substr(bs + 1);
            std::wstring rest;
            const uint8_t kind = SkClassifyLeaf(leaf, &rest);

            ix->by_hash[r.hash].push_back((uint32_t)ix->rows.size());
            if (kind == kSkLoaderCb || kind == kSkMultiplierCb) {
                ix->callback_hashes.insert(r.hash);
                if (r.ns_id != SkIndex::kNoNs) callbacks.push_back({ r.ns_id, std::move(rest), r.hash });
            } else if (kind == kSkScale && r.ns_id != SkIndex::kNoNs) {
                scales.push_back({ r.ns_id, std::move(rest), r.hash });
            }
            ix->rows.push_back(r);
        }
    }
    size_t n_sets = 0;
    for (const SkNamed& c : callbacks) {
        std::vector<ShapeKeySet>& sets = ix->sets_by_ns[c.ns_id];
        if (std::any_of(sets.begin(), sets.end(), [&](const ShapeKeySet& s) { return s.cb == c.hash; })) continue;
        unsigned scale = 0;
        for (const SkNamed& s : scales)
            if (s.ns_id == c.ns_id && !_wcsicmp(s.rest.c_str(), c.rest.c_str())) {
                scale = s.hash;
                break;
            }
        sets.push_back({ c.hash, scale });
        ++n_sets;
    }
    ix->FillNamed();
    g_sk_index.Publish(ix);
    logger::write("PORT: shapekey section index rebuilt: %zu sections, %zu namespaces, %zu hashes, "
                  "%zu callback hashes, %zu shapekey sets in %zu namespaces",
        ix->rows.size(), ix->ns.size(), ix->by_hash.size(), ix->callback_hashes.size(), n_sets, ix->sets_by_ns.size());
}

bool TextureOverrideHashKnown(uint32_t h)
{
    const SkIndex* ix = g_sk_index.Get();
    return !ix || ix->Names(h);
}

void RebuildParseSnapshots()
{
    RebuildOverrideHashes();
    RebuildShapeKeyIndex();
}

// Of one load, as it is first asked for. The keys of the last one are gone by then, and clearing a map may hash them to
// find what to clear. So that map goes as a whole, which asks nothing of its keys.
template <class Map, class Fill> Map& IndexOfLoad(Fill fill)
{
    static auto& m = *new std::optional<Map>();
    static unsigned built_for = ~0u;
    if (built_for != g_generation) {
        built_for = g_generation;
        fill(m.emplace());
    }
    return *m;
}

std::unordered_map<std::wstring_view, TextureOverride*>& SectionIndex()
{
    return IndexOfLoad<std::unordered_map<std::wstring_view, TextureOverride*>>([](auto& m) {
        for (auto& kv : G->mTextureOverrideMap)
            for (TextureOverride& to : kv.second) m.emplace(to.ini_section, &to);
    });
}

std::unordered_map<std::wstring_view, ExplicitCommandListSection*>& ExplicitIndex()
{
    return IndexOfLoad<std::unordered_map<std::wstring_view, ExplicitCommandListSection*>>([](auto& m) {
        m.reserve(explicitCommandListSections.size());
        for (auto& kv : explicitCommandListSections) m.emplace(kv.first, &kv.second);
    });
}

std::unordered_map<const void*, const std::wstring*>& ExplicitNameIndex()
{
    return IndexOfLoad<std::unordered_map<const void*, const std::wstring*>>([](auto& m) {
        m.reserve(explicitCommandListSections.size());
        for (auto& kv : explicitCommandListSections) m.emplace(&kv.second, &kv.first);
    });
}

std::unordered_map<const void*, const std::wstring*>& CustomResourceNameIndex()
{
    return IndexOfLoad<std::unordered_map<const void*, const std::wstring*>>([](auto& m) {
        m.reserve(customResources.size());
        for (auto& kv : customResources) m.emplace(&kv.second, &kv.first);
    });
}

bool HasSection(const wchar_t* fq_section)
{
    if (!g_loaded || !fq_section) return false;
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    const std::wstring w = fq_section;
    return SectionIndex().count(w) != 0 || ExplicitIndex().count(w) != 0;
}

bool GetSectionValue(const wchar_t* fq_section, const wchar_t* key, wchar_t* out, size_t out_chars)
{
    if (!out || !out_chars) return false;
    out[0] = 0;
    if (!g_loaded || !fq_section || !key) return false;

    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    IniSectionVector* sv = nullptr;
    GetIniSection(&sv, fq_section); // theirs; empty vector if the section is unknown
    if (!sv) return false;
    for (const IniLine& l : *sv) {
        if (!equal_insensitive(l.first, key)) continue;
        out[l.second.copy(out, out_chars - 1)] = 0;
        return true; // FIRST wins, as their own lookups do
    }
    return false;
}

bool TextureOverrideDeclaresHash(unsigned hash)
{
    if (!g_loaded || !hash) return false;
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    return G->mTextureOverrideMap.find(hash) != G->mTextureOverrideMap.end();
}

bool ShapeKeyCallbackDeclaresHash(unsigned hash)
{
    if (!g_loaded || !hash) return false;
    const SkIndex* ix = g_sk_index.Get();
    return ix && ix->callback_hashes.find(hash) != ix->callback_hashes.end();
}

std::vector<ShapeKeySet> ModDeclaredShapeKeySets(const wchar_t* ns)
{
    if (!g_loaded || !ns || !*ns) return {};
    const SkIndex* ix = g_sk_index.Get();
    if (!ix) return {};
    const uint32_t id = ix->FindNs(ns);
    if (id == SkIndex::kNoNs) return {};
    auto it = ix->sets_by_ns.find(id);
    return (it == ix->sets_by_ns.end()) ? std::vector<ShapeKeySet>() : it->second;
}

void ForEachBufferResize(
    void (*cb)(unsigned hash, unsigned stride, unsigned count, const wchar_t* section, void* user), void* user)
{
    if (!g_loaded || !cb) return;
    std::lock_guard<EngineMutex> engine_lk(EngineLock());

    for (auto& kv : G->mTextureOverrideMap) {
        for (TextureOverride& to : kv.second) {
            if (to.override_byte_width <= 0) continue; // -1 = this section declares no resize
            cb(kv.first, 1u, (unsigned)to.override_byte_width, to.ini_section.c_str(), user);
        }
    }
}

void ForEachTextureOverrideConfig(
    void (*cb)(unsigned hash, int byte_width, int num_elements, int match_priority, const wchar_t* section, void* user),
    void* user)
{
    if (!g_loaded || !cb) return;
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    for (auto& kv : G->mTextureOverrideMap) {
        for (TextureOverride& to : kv.second) {
            cb(kv.first, to.override_byte_width, to.override_num_elements, to.priority, to.ini_section.c_str(), user);
        }
    }
}

bool AllowBufferResize()
{
    return g_loaded && G->allow_buffer_resize;
}

static bool ListReaches(const CommandList* cl, const void* inner, int depth)
{
    if (!cl || depth > 8) return false;
    for (const auto& c : cl->commands) {
        const CommandListCommand* cmd = MigotoPort::g_command_observer.Unwrap(c.get());
        if (const RunExplicitCommandList* e = known_cast<const RunExplicitCommandList*>(cmd)) {
            if ((const void*)e->command_list_section == inner) return true;
            if (e->command_list_section &&
                (ListReaches(&e->command_list_section->command_list, inner, depth + 1) ||
                    ListReaches(&e->command_list_section->post_command_list, inner, depth + 1)))
                return true;
        } else if (const RunLinkedCommandList* r = known_cast<const RunLinkedCommandList*>(cmd)) {
            if (ListReaches(r->link, inner, depth + 1)) return true;
        }
    }
    return false;
}

bool ListNests(const void* outer_section, const void* inner_section)
{
    if (!outer_section || !inner_section || outer_section == inner_section) return false;
    const auto* o = static_cast<const ExplicitCommandListSection*>(outer_section);
    return ListReaches(&o->command_list, inner_section, 0) || ListReaches(&o->post_command_list, inner_section, 0);
}

bool ModDeclaresHash(const wchar_t* ns, unsigned hash)
{
    if (!g_loaded || !hash || !ns || !*ns) return false;
    const SkIndex* ix = g_sk_index.Get();
    if (!ix) return false;
    auto bh = ix->by_hash.find(hash);
    if (bh == ix->by_hash.end()) return false;
    const uint32_t id = ix->FindNs(ns);
    if (id == SkIndex::kNoNs) return false;
    for (uint32_t ri : bh->second)
        if (ix->rows[ri].ns_id == id) return true;
    return false;
}

bool GetIniParam(unsigned texel, float out_rgba[4])
{
    for (int i = 0; i < 4; ++i) out_rgba[i] = 0.f;
    if (!g_loaded) return false;
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    if (texel >= G->iniParams.size()) return false;
    out_rgba[0] = G->iniParams[texel].x;
    out_rgba[1] = G->iniParams[texel].y;
    out_rgba[2] = G->iniParams[texel].z;
    out_rgba[3] = G->iniParams[texel].w;
    return true;
}

namespace {
std::wstring LowerNs(const wchar_t* ns)
{
    std::wstring s = ns ? ns : L"";
    for (auto& ch : s) ch = LowerCase(ch);
    return s;
}

bool Linkable(ShaderRegexGroup& g)
{
    return g.filter_index != FLT_MAX || !g.command_list.noop() || !g.post_command_list.noop();
}

std::wstring GroupId(const std::wstring& key)
{
    const size_t a = key.find(L'\\');
    const size_t b = key.rfind(L'\\');
    if (a == std::wstring::npos || b <= a) return std::wstring();
    return LowerNs(key.substr(a + 1).c_str());
}

std::wstring GroupId(const wchar_t* ns, const wchar_t* group)
{
    return LowerNs(ns) + L"\\" + LowerNs(group);
}

struct ShaderRegexLinks {
    std::mutex mtx;
    unsigned gen = ~0u;
    std::unordered_map<uint64_t, ShaderRegexGroup*> linked;
    std::unordered_map<std::wstring, ShaderRegexGroup*> loaded;
    void ForReload()
    {
        if (gen == g_generation) return;
        gen = g_generation;
        linked.clear();
        loaded.clear();
        for (auto& kv : shader_regex_groups) {
            if (!Linkable(kv.second)) continue;
            const std::wstring id = GroupId(kv.first);
            if (!id.empty()) loaded.emplace(id, &kv.second);
        }
    }
};
ShaderRegexLinks g_regex_links;
} // namespace

// Engine lock held. Null for one that is not loaded.
static const ShaderRegexGroup* LinkableGroup(const wchar_t* ns, const wchar_t* group)
{
    static struct {
        const wchar_t* ns;
        const wchar_t* group;
        unsigned gen;
        const ShaderRegexGroup* found;
    } s_asked{}; // every draw of a Mod asks for the same group, by the same two constants
    if (s_asked.ns == ns && s_asked.group == group && s_asked.gen == g_generation) return s_asked.found;
    std::lock_guard<std::mutex> l(g_regex_links.mtx);
    g_regex_links.ForReload();
    const auto at = g_regex_links.loaded.find(GroupId(ns, group));
    s_asked = { ns, group, g_generation, at == g_regex_links.loaded.end() ? nullptr : at->second };
    return s_asked.found;
}

bool ShaderRegexGroupLoaded(const wchar_t* ns, const wchar_t* group)
{
    if (!g_loaded || !ns || !group) return false;
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    const ShaderRegexGroup* const g = LinkableGroup(ns, group);
    return g && !g->off;
}

bool ShaderRegexGroupOff(const wchar_t* ns, const wchar_t* group)
{
    if (!g_loaded || !ns || !group) return false;
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    const ShaderRegexGroup* const g = LinkableGroup(ns, group);
    return g && g->off;
}

bool ShaderRegexLinked(uint64_t ini_hash)
{
    std::lock_guard<std::mutex> l(g_regex_links.mtx);
    return g_regex_links.gen == g_generation && g_regex_links.linked.count(ini_hash) != 0;
}

bool LinkShaderRegexGroup(uint64_t ini_hash, const wchar_t* ns, const wchar_t* group)
{
    if (!g_loaded || !ini_hash || !ns || !group) return false;
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    const std::wstring want = GroupId(ns, group);
    ShaderRegexGroup* found = nullptr;
    const std::wstring* name = nullptr;
    for (auto& kv : shader_regex_groups) {
        if (!Linkable(kv.second) || GroupId(kv.first) != want) continue;
        found = &kv.second;
        name = &kv.first;
        break;
    }
    if (!found) return false;
    {
        std::lock_guard<std::mutex> l(g_regex_links.mtx);
        g_regex_links.ForReload();
        if (!g_regex_links.linked.emplace(ini_hash, found).second) return true;
    }
    const bool added = !G->mShaderOverrideMap.count(ini_hash);
    found->link_command_lists_and_filter_index(ini_hash);
    if (added) RebuildOverrideHashes();
    logger::write("SHADERREGEX-LINK %016llx -> [%ls] filter_index=%g: the addon's own patch of this shader stands for "
                  "the group's regex match",
        (unsigned long long)ini_hash, name->c_str(),
        found->filter_index == FLT_MAX ? -1.0 : (double)found->filter_index);
    return true;
}

namespace {

// A [CustomShader] that draws in place of the matched shader (handling = skip, draw = from_caller) from a file
// keeping the DX11 assembly of the shader it replaces: that shader's target writes (regex_replace_fit.h).
struct RegexReplacement {
    std::wstring file;
    std::vector<RegexBodyStore> stores;
};

bool DrawsInPlace(const CustomShader& cs)
{
    bool skip = false;
    bool from_caller = false;
    for (const auto& c : cs.command_list.commands) {
        const CommandListCommand* cmd = MigotoPort::g_command_observer.Unwrap(c.get());
        skip |= known_cast<const SkipCommand*>(cmd) != nullptr;
        const DrawCommand* d = known_cast<const DrawCommand*>(cmd);
        from_caller |= d && d->type == DrawCommandType::FROM_CALLER;
    }
    return skip && from_caller;
}

void CustomShadersRun(const CommandList& list, std::vector<const CustomShader*>& out,
    std::unordered_set<const CommandList*>& seen)
{
    if (!seen.insert(&list).second) return;
    for (const auto& c : list.commands) {
        const CommandListCommand* cmd = MigotoPort::g_command_observer.Unwrap(c.get());
        if (const RunCustomShaderCommand* r = known_cast<const RunCustomShaderCommand*>(cmd)) {
            if (r->custom_shader && std::find(out.begin(), out.end(), r->custom_shader) == out.end())
                out.push_back(r->custom_shader);
        } else if (const IfCommand* i = known_cast<const IfCommand*>(cmd)) {
            for (const auto* l : { &i->true_commands_pre, &i->true_commands_post, &i->false_commands_pre,
                     &i->false_commands_post })
                if (*l) CustomShadersRun(**l, out, seen);
        } else if (const RunExplicitCommandList* e = known_cast<const RunExplicitCommandList*>(cmd)) {
            if (e->command_list_section) {
                CustomShadersRun(e->command_list_section->command_list, out, seen);
                CustomShadersRun(e->command_list_section->post_command_list, out, seen);
            }
        }
    }
}

std::vector<RegexReplacement> Replacements(const ShaderRegexGroup& g)
{
    std::vector<const CustomShader*> run;
    std::unordered_set<const CommandList*> seen;
    CustomShadersRun(g.command_list, run, seen);
    CustomShadersRun(g.post_command_list, run, seen);
    std::vector<RegexReplacement> out;
    for (const CustomShader* cs : run) {
        RegexReplacement r;
        const bool replaces = DrawsInPlace(*cs);
        const bool file = PortCustomShaderPsFile(cs, &r.file);
        bool kept = false;
        if (replaces && file) {
            std::ifstream in(r.file, std::ios::binary);
            const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            kept = RegexReplaceRefParse(text, r.stores);
        }
        logger::report("SHADERREGEX-DX12 [%ls] runs a [CustomShader] with ps %ls: %s", g.ini_section.c_str(),
            file ? r.file.c_str() : L"(none)",
            !replaces ? "not drawn in place (handling = skip, draw = from_caller)"
            : !file   ? "no ps file"
            : !kept   ? "the file keeps no DX11 assembly"
                      : "a replacement, its DX11 target writes compared");
        if (kept) out.push_back(std::move(r));
    }
    return out;
}

// Route only texture-gated discard inserts independently of global A29. Never infer
// a material from the shader hash or the presence of a particular mod directory.
static unsigned MaskSlot(const ShaderRegexGroup& group)
{
    if (group.declarations.size() != 1 || group.patterns.size() != 1 ||
        !group.shader_models.count("ps_5_0")) return 0;
    const std::string decl = Dx11Trim(group.declarations.front());
    constexpr std::string_view prefix = "dcl_resource_texture2d (float,float,float,float) t";
    if (!decl.starts_with(prefix)) return 0;
    unsigned slot = 0;
    const auto end = decl.data() + decl.size();
    const auto parsed = std::from_chars(decl.data() + prefix.size(), end, slot);
    if (parsed.ec != std::errc{} || parsed.ptr != end || slot < 64 || slot >= 128) return 0;
    const std::string& code = group.patterns.begin()->second.replace;
    if (code.find("resinfo_indexable(texture2d)") == std::string::npos ||
        code.find("ld_indexable(texture2d)") == std::string::npos ||
        code.find("if_nz") == std::string::npos || code.find("discard_nz") == std::string::npos) return 0;
    return slot;
}

// Run the loaded pattern and replacement on a small DX11 power curve. Only adopt the
// native implementation when the rule really inserts this dual-texture operation and
// preserves the surrounding code. This runs once per parse, never on a character draw.
static bool StarRule(ShaderRegexGroup& group)
{
    if (group.declarations.size() != 2 || group.patterns.size() != 1 || !group.shader_models.count("ps_5_0") ||
        Linkable(group) || Dx11Trim(group.declarations[0]) != "dcl_resource_texture2d (float,float,float,float) t116" ||
        Dx11Trim(group.declarations[1]) != "dcl_resource_texture2d (float,float,float,float) t117") return false;
    auto& pattern = group.patterns.begin()->second;
    if (!pattern.regex || !pattern.do_replace) return false;
    const std::string prefix = "dcl_input_ps linear v2.xy\nmul r5.x, r5.x, l(600.000000)\n"
        "sample_b_indexable(texture2d)(float,float,float,float) r6.w, r4.xyxx, t2.xyzw, s3, cb0[149].y\n";
    const std::string gate = "ge r5.x, l(0.000000), r6.w\nlog r6.w, r6.w\nmul r6.w, r6.w, cb4[9].y\n"
        "exp r6.w, r6.w\nmovc r6.w, r5.x, l(0), r6.w\nmul r7.xyz, r7.xyzx, r6.wwww\n"
        "mad r7.xyz, v3.yyyy, cb4[2].xyzx, r7.xyzx\n";
    // With dcl_temps = 8, the engine assigns Delta, Gate, Normal and UV in lexical order.
    std::string probe = prefix + gate;
    if (!pattern.patch(&probe, &group.temp_regs, 8)) return false;
    const auto compact = [](std::string text) {
        std::erase_if(text, [](char c) { return c == ' ' || c == '\n' || c == '\r' || c == '\t'; });
        return text;
    };
    return compact(probe) == compact(prefix +
        "resinfo_indexable(texture2d)(float,float,float,float) r9.xy, l(0), t116.xyzw\n"
        "if_nz r9.x\nmov r11.xy, v2.xyxx\n"
        "sample_indexable(texture2d)(float,float,float,float) r10.xyz, r11.xyxx, t116.xyzw, s1\n"
        "sample_indexable(texture2d)(float,float,float,float) r8.xyz, r11.xyxx, t117.xyzw, s1\n"
        "add r8.xyz, r8.xyzx, -r10.xyzx\nmax r9.x, |r8.x|, |r8.y|\nmax r9.x, r9.x, |r8.z|\n"
        "add r9.y, r8.z, -r8.x\nmin r9.x, r9.x, r9.y\nmad_sat r9.x, r9.x, l(12.500000), l(-0.500000)\n"
        "mul r6.w, r6.w, r9.x\nendif\n" + gate);
}

struct RegexSnapGroup {
    // What changes while the scripts stay loaded, as its Mod is switched off or on (ShaderRegexSwitched).
    struct Live {
        std::atomic<bool> off{ false };
        std::atomic<unsigned> mask_slot{ 0 };
    };
    std::unique_ptr<Live> live = std::make_unique<Live>();
    unsigned mask_slot = 0; // the one it reads, should it alone own such a mask: then live->mask_slot has it
    std::wstring key;
    std::string stages; // 'v', 'p', 'c', ... from shader_model
    std::vector<RegexFitPattern> patterns;
    std::vector<RegexReplacement> replacements;
    bool patches = false;
    bool usable = true;
    unsigned linked = 0;
    unsigned held = 0;
    unsigned declined = 0;
    std::unique_ptr<ShaderRegexGroup> own; // a code-changing group's copy: its patterns run off the engine lock
    std::string key_text;
};

struct RegexSnap {
    unsigned serial = 0;
    std::vector<RegexSnapGroup> groups;
    std::vector<std::wstring> star_namespaces;
    ShaderRegexPatch star;
    bool selects = false;
    RegexSnap() = default;
    RegexSnap(const RegexSnap&) = delete;
    RegexSnap& operator=(const RegexSnap&) = delete;
    ~RegexSnap()
    {
        for (RegexSnapGroup& g : groups)
            for (RegexFitPattern& p : g.patterns) {
                pcre2_code_free(p.code);
                if (p.probe) pcre2_code_free(p.probe);
            }
    }
};

std::mutex g_regex_snap_mtx;
std::shared_ptr<RegexSnap> g_regex_snap;
unsigned g_regex_snap_load = ~0u; // the load of the scripts it is of; engine lock
std::atomic<unsigned> g_regex_switches{ 0 };
std::atomic<int> g_regex_state{ (int)ShaderRegexState::Unknown };
std::atomic<unsigned> g_regex_serial{ 0 };
std::atomic<bool> g_regex_enabled{ false };
std::atomic<bool> g_mask_enabled{ false };
std::atomic<unsigned> g_mask_slot{ 0 };
std::atomic<unsigned> g_regex_stages{ 0 };

std::shared_ptr<RegexSnap> RegexSnapNow()
{
    std::lock_guard<std::mutex> l(g_regex_snap_mtx);
    return g_regex_snap;
}

// For a group whose instruction lines were settled by `body`: empty when the group has no replacement to compare, or
// `body` writes its targets as one of them does; otherwise why the first one does not fit.
std::wstring ReplacementDiffers(const RegexSnapGroup& g, const RegexBody* body)
{
    if (!body || g.replacements.empty()) return L"";
    std::wstring first;
    for (const RegexReplacement& r : g.replacements) {
        const std::string why = RegexReplaceDiffers(r.stores, *body);
        if (why.empty()) return L"";
        if (first.empty()) first = std::wstring(why.begin(), why.end()) + L" (" + r.file + L")";
    }
    return first;
}

// What one match added to a shader's override, so A29 can take exactly that off again. Engine lock.
struct RegexLink {
    uint64_t hash = 0;
    ShaderRegexGroup* group = nullptr;
    bool created = false; // the shader had no override before
    bool set_filter = false;
    CommandList::Commands pre;
    CommandList::Commands post;
};
struct RegexApplied {
    std::vector<RegexLink> links;
    std::vector<ShaderOverrideMap::node_type> taken_out; // a draw being recorded may still hold one's post list (QueuePost)
};

RegexApplied& Applied()
{
    static RegexApplied* const a = new RegexApplied; // never destroyed: the engine's own globals go first at exit
    return *a;
}

void LinkSelected(ShaderRegexGroup& group, uint64_t hash)
{
    RegexLink l;
    l.hash = hash;
    l.group = &group;
    size_t pre = 0;
    size_t post = 0;
    bool no_filter = true;
    if (const auto was = G->mShaderOverrideMap.find(hash); was != G->mShaderOverrideMap.end()) {
        pre = was->second.command_list.commands.size();
        post = was->second.post_command_list.commands.size();
        no_filter = was->second.filter_index == FLT_MAX;
    } else
        l.created = true;
    group.link_command_lists_and_filter_index(hash);
    const auto it = G->mShaderOverrideMap.find(hash);
    if (it == G->mShaderOverrideMap.end()) return;
    const ShaderOverride& so = it->second;
    l.set_filter = no_filter && so.filter_index != FLT_MAX;
    l.pre.assign(so.command_list.commands.begin() + pre, so.command_list.commands.end());
    l.post.assign(so.post_command_list.commands.begin() + post, so.post_command_list.commands.end());
    if (l.created || l.set_filter || !l.pre.empty() || !l.post.empty()) Applied().links.push_back(std::move(l));
}

void EraseCommands(CommandList::Commands& from, const CommandList::Commands& linked)
{
    for (const auto& l : linked) {
        const CommandListCommand* const want = MigotoPort::g_command_observer.Unwrap(l.get());
        const auto it = std::find_if(from.begin(), from.end(),
            [want](const auto& c) { return MigotoPort::g_command_observer.Unwrap(c.get()) == want; });
        if (it != from.end()) from.erase(it);
    }
}

void UnlinkSelected()
{
    RegexApplied& applied = Applied();
    for (const RegexLink& l : applied.links) {
        const auto it = G->mShaderOverrideMap.find(l.hash);
        if (it == G->mShaderOverrideMap.end()) continue;
        EraseCommands(it->second.command_list.commands, l.pre);
        EraseCommands(it->second.post_command_list.commands, l.post);
        if (l.set_filter) it->second.filter_index = FLT_MAX;
    }
    {
        std::lock_guard<std::mutex> l(g_regex_links.mtx);
        if (g_regex_links.gen == g_generation)
            for (const RegexLink& a : applied.links)
                if (const auto own = g_regex_links.linked.find(a.hash); a.set_filter && own != g_regex_links.linked.end())
                    own->second->link_command_lists_and_filter_index(a.hash);
    }
    size_t removed = 0;
    for (const RegexLink& l : applied.links) {
        if (!l.created) continue;
        const auto it = G->mShaderOverrideMap.find(l.hash);
        if (it == G->mShaderOverrideMap.end()) continue;
        const ShaderOverride& so = it->second;
        if (!so.command_list.commands.empty() || !so.post_command_list.commands.empty() || so.filter_index != FLT_MAX)
            continue;
        applied.taken_out.push_back(G->mShaderOverrideMap.extract(it));
        ++removed;
    }
    logger::write("SHADERREGEX-DX12: turned off, %zu match(es) taken off, %zu shader(s) left without an override",
        applied.links.size(), removed);
    applied.links.clear();
    ShaderMapsChanged();
    RebuildOverrideHashes();
}

} // namespace

bool StarCoverageFor(const wchar_t* ns)
{
    if (!ns || !*ns || !g_mask_enabled.load(std::memory_order_acquire)) return false;
    const auto snap = RegexSnapNow();
    if (!snap) return false;
    for (const auto& name : snap->star_namespaces)
        if (!_wcsicmp(ns, name.c_str())) return true;
    return false;
}

bool StarCoveragePlan(unsigned serial, ShaderRegexPatch& patch)
{
    if (!g_mask_enabled.load(std::memory_order_acquire)) return false;
    const auto snap = RegexSnapNow();
    if (!snap || snap->serial != serial || snap->star_namespaces.empty()) return false;
    patch = snap->star;
    return true;
}

namespace {
// If more than one group could own the same draw, normal INI composition is kept.
unsigned AssignMaskSlots(const std::vector<RegexSnapGroup>& groups)
{
    unsigned slot = 0;
    unsigned owners = 0;
    for (const RegexSnapGroup& g : groups)
        if (g.mask_slot && !g.live->off.load(std::memory_order_relaxed)) {
            slot = g.mask_slot;
            ++owners;
        }
    for (const RegexSnapGroup& g : groups)
        g.live->mask_slot.store(owners == 1 ? g.mask_slot : 0u, std::memory_order_release);
    return owners == 1 ? slot : 0;
}

// The filter index of a shader that groups are linked to is that of the first one which is on and has one.
void FollowFilterIndex(const std::vector<std::pair<uint64_t, ShaderRegexGroup*>>& links, uint64_t hash,
    const ShaderRegexGroup& changed)
{
    const auto at = G->mShaderOverrideMap.find(hash);
    if (at == G->mShaderOverrideMap.end() || changed.filter_index == FLT_MAX) return;
    float& now = at->second.filter_index;
    if (changed.off) {
        if (now != changed.filter_index) return; // another one's
        now = FLT_MAX;
    }
    for (const auto& [shader, group] : links)
        if (shader == hash && !group->off && now == FLT_MAX) now = group->filter_index;
}
} // namespace

void ShaderRegexSwitched(std::span<const uint32_t> changed)
{
    if (g_regex_snap_load != g_generation) return; // a parse is under way, which looks at `off` itself
    std::vector<std::pair<uint64_t, ShaderRegexGroup*>> links;
    for (const RegexLink& l : Applied().links) links.emplace_back(l.hash, l.group);
    {
        std::lock_guard<std::mutex> l(g_regex_links.mtx);
        if (g_regex_links.gen == g_generation) links.insert(links.end(), g_regex_links.linked.begin(), g_regex_links.linked.end());
    }
    std::unordered_set<const ShaderRegexGroup*> groups;
    for (const uint32_t i : changed) groups.insert(shader_regex_group_index[i]);
    for (const auto& [hash, group] : links)
        if (groups.contains(group)) FollowFilterIndex(links, hash, *group);
    ShaderMapsChanged();

    const std::shared_ptr<RegexSnap> snap = RegexSnapNow();
    bool code = false;
    for (const RegexSnapGroup& g : snap->groups) {
        const auto at = shader_regex_groups.find(g.key);
        if (at == shader_regex_groups.end() || !groups.contains(&at->second)) continue;
        g.live->off.store(at->second.off, std::memory_order_release);
        code |= g.patches && g.usable;
    }
    if (!code) return;
    g_mask_slot.store(AssignMaskSlots(snap->groups), std::memory_order_release);
    g_regex_switches.fetch_add(1, std::memory_order_release);
}

unsigned ShaderRegexSwitches()
{
    return g_regex_switches.load(std::memory_order_acquire);
}

std::unordered_set<std::wstring> ShaderRegexGroupsOff()
{
    std::unordered_set<std::wstring> out;
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    for (const auto& [key, group] : shader_regex_groups)
        if (group.off && !group.patterns.empty()) out.insert(group.ini_section);
    return out;
}

unsigned ShaderRegexMaskSlot()
{
    return g_mask_enabled.load(std::memory_order_relaxed) ? g_mask_slot.load(std::memory_order_acquire) : 0;
}

bool ShaderRegexStageWanted(char stage)
{
    return stage >= 'a' && stage <= 'z' &&
        (g_regex_stages.load(std::memory_order_acquire) & (1u << (stage - 'a'))) != 0;
}

void EnableShaderRegex(bool on, bool auto_masks)
{
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    g_mask_enabled.store(on || auto_masks, std::memory_order_release);
    if (g_regex_enabled.exchange(on, std::memory_order_release) == on || !g_loaded) return;
    if (on)
        ShaderRegexParsed();
    else
        UnlinkSelected();
}

bool ShaderRegexEnabled()
{
    return g_regex_enabled.load(std::memory_order_acquire);
}

void ShaderRegexParsed()
{
    Applied().links.clear();
    Applied().taken_out.clear();
    auto snap = std::make_shared<RegexSnap>();
    snap->serial = g_regex_serial.load(std::memory_order_relaxed) + 1;
    const bool global = ShaderRegexEnabled();
    unsigned stages = 0;
    unsigned selecting = 0;
    unsigned patching = 0;
    std::wstring patch_names;
    for (auto& kv : shader_regex_groups) {
        RegexSnapGroup g;
        g.key = kv.first;
        g.live->off.store(kv.second.off, std::memory_order_relaxed);
        for (const std::string& model : kv.second.shader_models)
            if (model.size() > 1 && model[1] == 's' && g.stages.find(model[0]) == std::string::npos)
                g.stages += model[0];
        if (StarRule(kv.second)) {
            const std::wstring ns = MiraPort::NamespaceOf(kv.second.ini_section);
            if (!ns.empty()) {
                snap->star_namespaces.push_back(ns);
                snap->star.group = kv.second.ini_section;
                snap->star.key_text = "star-coverage-v1";
                snap->star.insert.at = RegexInsertAt::StarCoverage;
                snap->star.insert.decls = kv.second.declarations;
                logger::write("SHADERREGEX-DX12 [%ls]: draw-local star coverage on t116 and t117",
                    kv.second.ini_section.c_str());
                continue;
            }
        }
        // When global matching is disabled, only the draw-local path needs compiled patterns.
        // The overlay rebuilds the complete snapshot on enable.
        if (!global && (Linkable(kv.second) || !MaskSlot(kv.second))) continue;
        // Only selection groups use the partial-match probe. A patch runs its own complete
        // patterns below, so never copy or JIT the same PCRE2 code a second time here.
        for (const auto& pk : kv.second.patterns) {
            g.patches |= pk.second.do_replace;
            if (!pk.second.regex) g.usable = false;
        }
        for (auto& pk : kv.second.patterns) {
            if (g.patches || !g.usable) break;
            RegexFitPattern p;
            p.code = pk.second.regex ? pcre2_code_copy(pk.second.regex) : nullptr;
            if (!p.code) {
                g.usable = false;
                continue;
            }
            pcre2_jit_compile(p.code, PCRE2_JIT_COMPLETE | PCRE2_JIT_PARTIAL_HARD);
            if (ShaderRegexPatternText(pk.second.regex, &p.text)) {
                p.probe = RegexFitProbe(p.text);
                p.needs_known = RegexFitNeeds(p.text, p.needs);
            }
            g.patterns.push_back(std::move(p));
        }
        if (!g.patches && !Linkable(kv.second)) g.usable = false;
        if (g.usable && kv.second.patterns.empty()) {
            g.usable = false;
            logger::report("SHADERREGEX-DX12 [%ls] has no pattern: it names every shader of its model, not linked",
                kv.second.ini_section.c_str());
        }
        if (g.usable && !g.patches) g.replacements = Replacements(kv.second);
        if (g.usable && g.patches) {
            g.own = std::make_unique<ShaderRegexGroup>();
            g.own->ini_section = kv.second.ini_section;
            g.own->shader_models = kv.second.shader_models;
            g.own->temp_regs = kv.second.temp_regs;
            g.own->declarations = kv.second.declarations;
            for (auto& pk : kv.second.patterns) {
                ShaderRegexPattern& p = g.own->patterns[pk.first];
                p.regex = pcre2_code_copy(pk.second.regex);
                if (!p.regex) {
                    g.usable = false;
                    break;
                }
                pcre2_jit_compile(p.regex, 0);
                p.replace = pk.second.replace;
                p.do_replace = pk.second.do_replace;
                std::string text;
                ShaderRegexPatternText(pk.second.regex, &text);
                g.key_text += text + "\n" + p.replace + "\n";
            }
            for (const std::string& d : kv.second.declarations) g.key_text += d + "\n";
            for (const std::string& t : kv.second.temp_regs) g.key_text += t + " ";
        }
        if (g.usable && g.patches) {
            if (!Linkable(kv.second)) g.mask_slot = MaskSlot(*g.own);
            ++patching;
            patch_names += (patch_names.empty() ? L"[" : L", [") + kv.second.ini_section + L"]";
        } else if (g.usable)
            ++selecting;
        if (g.usable)
            for (char stage : g.stages)
                if (stage >= 'a' && stage <= 'z') stages |= 1u << (stage - 'a');
        snap->groups.push_back(std::move(g));
    }
    const unsigned mask_slot = AssignMaskSlots(snap->groups);
    snap->selects = selecting != 0;
    g_mask_slot.store(mask_slot, std::memory_order_release);
    g_regex_stages.store(stages, std::memory_order_release);
    if (mask_slot) logger::write("SHADERREGEX-DX12: local mask on ps-t%u, compiled on first bound draw", mask_slot);
    {
        std::lock_guard<std::mutex> l(g_regex_snap_mtx);
        g_regex_snap = snap;
    }
    g_regex_snap_load = g_generation;
    g_regex_serial.store(snap->serial, std::memory_order_release);
    g_regex_state.store((int)(selecting || patching || (!global && !shader_regex_groups.empty())
            ? ShaderRegexState::Yes : ShaderRegexState::No),
        std::memory_order_release);
    if (selecting || patching)
        logger::write("SHADERREGEX-DX12: %u group(s) select shaders by their DX11 view; %u change shader code and are "
                      "patched into pixel shaders for the port's draws%s%ls",
            selecting, patching, patching ? ": " : "", patch_names.c_str());
}

ShaderRegexState ShaderRegexWanted(unsigned* serial)
{
    if (serial) *serial = g_regex_serial.load(std::memory_order_acquire);
    const ShaderRegexState parsed = (ShaderRegexState)g_regex_state.load(std::memory_order_acquire);
    return parsed == ShaderRegexState::Yes && !ShaderRegexEnabled() ? ShaderRegexState::Off : parsed;
}

bool ShaderRegexSelect(const ShaderRegexInput* shaders, size_t n, unsigned serial)
{
    const std::shared_ptr<RegexSnap> snap = RegexSnapNow();
    if (!snap || snap->serial != serial) return false;
    if (!snap->selects) return true;
    std::vector<std::pair<size_t, size_t>> hits;
    for (size_t s = 0; s < n; ++s) {
        if (!shaders[s].view) continue;
        std::vector<size_t> yes;
        const RegexSnapGroup* maybe = nullptr;
        for (size_t gi = 0; gi < snap->groups.size(); ++gi) {
            const RegexSnapGroup& g = snap->groups[gi];
            if (!g.usable || g.patches || g.stages.find(shaders[s].stage) == std::string::npos) continue;
            bool by_body = false;
            const RegexFit fit = RegexGroupFit(g.patterns, *shaders[s].view, shaders[s].body, &by_body);
            if (fit == RegexFit::Yes) {
                const std::wstring why = by_body ? ReplacementDiffers(g, shaders[s].body) : std::wstring();
#ifdef WWMI_DEBUG
                if (!g.replacements.empty())
                    logger::report("SHADERREGEX-DX12 [%ls] fits %c%c %016llx %s, %zu replacement(s), %zu target "
                                   "component(s) written: %ls",
                        g.key.c_str(), shaders[s].stage, 's', (unsigned long long)shaders[s].hash,
                        by_body ? "by its body" : "by its view", g.replacements.size(),
                        shaders[s].body ? shaders[s].body->stores.size() : (size_t)0,
                        why.empty() ? L"linked" : why.c_str());
#endif
                if (why.empty())
                    yes.push_back(gi);
                else if (snap->groups[gi].declined++ == 0)
                    logger::write("SHADERREGEX-DX12 [%ls] matches the view of %c%c %016llx but is not linked to it: "
                                  "%ls (first shader declined)",
                        g.key.c_str(), shaders[s].stage, 's', (unsigned long long)shaders[s].hash, why.c_str());
            } else if (fit == RegexFit::Maybe && !maybe)
                maybe = &g;
        }
        if (!maybe) {
            for (size_t gi : yes) hits.emplace_back(s, gi);
            continue;
        }
        for (size_t gi : yes)
            if (snap->groups[gi].held++ == 0)
                logger::write("SHADERREGEX-DX12 [%ls] matches the view of %c%c %016llx but is not linked to it: [%ls] "
                              "may match it too through instructions its body cannot settle (first shader held)",
                    snap->groups[gi].key.c_str(), shaders[s].stage, 's', (unsigned long long)shaders[s].hash,
                    maybe->key.c_str());
    }
    if (hits.empty()) return true;
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    if (g_regex_serial.load(std::memory_order_acquire) != serial || !ShaderRegexEnabled()) return false;
    bool new_override = false;
    for (const auto& [s, gi] : hits) {
        RegexSnapGroup& g = snap->groups[gi];
        const auto it = shader_regex_groups.find(g.key);
        if (it == shader_regex_groups.end()) continue;
        const uint64_t partner = shaders[s].paired;
        const uint64_t hash = partner && G->mShaderOverrideMap.count(partner) ? partner : shaders[s].hash;
        new_override |= G->mShaderOverrideMap.count(hash) == 0;
        LinkSelected(it->second, hash);
        if (g.linked++ == 0)
            logger::write("SHADERREGEX-DX12 [%ls] matches the view of %c%c %016llx: linked (first shader)",
                it->second.ini_section.c_str(), shaders[s].stage, 's', (unsigned long long)shaders[s].hash);
    }
    if (new_override) RebuildOverrideHashes();
    return true;
}

bool ShaderRegexPlan(const ShaderRegexInput* shaders, size_t n, unsigned serial, std::vector<ShaderRegexPatch>& out,
    unsigned mask_slot)
{
    const std::shared_ptr<RegexSnap> snap = RegexSnapNow();
    if (!snap || snap->serial != serial) return false;
    for (size_t s = 0; s < n; ++s) {
        if (!shaders[s].view || shaders[s].stage != 'p') continue;
        const std::string& view = *shaders[s].view;
        const std::string model = view.substr(0, view.find('\n'));
        std::string text = RegexInsertProbe(view);
        for (const RegexSnapGroup& g : snap->groups) {
            if (g.live->mask_slot.load(std::memory_order_acquire) != mask_slot || !g.own || !g.usable ||
                g.live->off.load(std::memory_order_acquire) || !g.own->shader_models.count(model))
                continue;
            const std::string before = text;
            bool match = false;
            bool patch = false;
            g.own->apply_regex_patterns(&text, &match, &patch);
            if (!match) {
                text = before;
                continue;
            }
            if (!patch) continue;
            ShaderRegexPatch p;
            p.hash = shaders[s].hash;
            p.group = g.own->ini_section;
            p.key_text = g.key_text;
            if (!RegexInsertFromPatch(before, text, p.insert, p.why)) p.insert = RegexInsert();
            if (mask_slot && (p.insert.at != RegexInsertAt::Entry || p.insert.decls.size() != 1 ||
                    p.insert.code.empty())) continue;
            out.push_back(std::move(p));
        }
    }
    return true;
}

void GetIniParams(float* out_rgba, int texels)
{
    if (!out_rgba || texels <= 0) return;
    for (int i = 0; i < texels * 4; ++i) out_rgba[i] = 0.f;
    if (!g_loaded) return;
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    const int n = (int)G->iniParams.size();
    for (int i = 0; i < texels && i < n; ++i) {
        out_rgba[i * 4 + 0] = G->iniParams[i].x;
        out_rgba[i * 4 + 1] = G->iniParams[i].y;
        out_rgba[i * 4 + 2] = G->iniParams[i].z;
        out_rgba[i * 4 + 3] = G->iniParams[i].w;
    }
}

bool SectionReadsPipelineState(const wchar_t* fq_section)
{
    if (!g_loaded || !fq_section) return false;
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    return PortReadsPipelineState(fq_section);
}

bool SectionFolder(const wchar_t* fq_section, wchar_t* out, size_t out_chars)
{
    if (!out || !out_chars) return false;
    out[0] = 0;
    if (!g_loaded || !fq_section) return false;
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    std::wstring folder;
    if (!PortSectionFolder(fq_section, &folder) || folder.empty()) return false;
    wcsncpy_s(out, out_chars, folder.c_str(), _TRUNCATE);
    return true;
}

void ForEachSectionKey(
    const wchar_t* fq_section, void (*cb)(const wchar_t* key, const wchar_t* val, void* user), void* user)
{
    if (!g_loaded || !fq_section || !cb) return;
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    IniSectionVector* sv = nullptr;
    GetIniSection(&sv, fq_section);
    if (!sv) return;
    std::wstring key, value; // the lines are pieces of the script's text, without a null character
    for (const IniLine& l : *sv) { // file order: a command list depends on it
        key = l.first;
        value = l.second;
        cb(key.c_str(), value.c_str(), user);
    }
}

void ForEachSectionLine(const wchar_t* fq_section, void (*cb)(const wchar_t* line, void* user), void* user)
{
    if (!g_loaded || !fq_section || !cb) return;
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    IniSectionVector* sv = nullptr;
    GetIniSection(&sv, fq_section);
    if (!sv) return;
    std::wstring line;
    for (const IniLine& l : *sv) {
        line = l.raw_line;
        cb(line.c_str(), user);
    }
}

static void ForEachSectionName(const std::function<void(std::wstring_view)>& fn)
{
    for (auto& kv : SectionIndex()) fn(kv.first);
    for (auto& kv : ExplicitIndex()) fn(kv.first);
}

namespace {
// Their names as they are asked for, without going through all of them: a large library has tens of thousands, and
// each Mod asks for a dozen while it is built.
struct SectionNames {
    struct Tail { // the last folder of the namespace and the section's own name
        uint64_t key;
        const std::wstring* name;
    };
    struct InNs {
        uint64_t key;
        const std::wstring* name;
        const TextureOverride* section; // null for a command list
        uint32_t hash;
    };
    std::vector<Tail> tails; // both sorted by key
    std::vector<InNs> in_ns;
};

uint64_t FoldedHash(std::wstring_view s)
{
    uint64_t h = 0xcbf29ce484222325;
    for (const wchar_t c : s)
        h = (h ^ LowerCase(c)) * 0x100000001b3;
    return h;
}

// The last two parts of "a\\b\\c\\d".
std::wstring_view TailOf(std::wstring_view name)
{
    size_t at = name.rfind(L'\\');
    at = at == name.npos || !at ? name.npos : name.rfind(L'\\', at - 1);
    return at == name.npos ? name : name.substr(at + 1);
}

const SectionNames& NamesNow()
{
    static auto* const names = new SectionNames;
    static unsigned built_for = 0;
    if (built_for == g_generation) return *names;
    built_for = g_generation;
    *names = {};
    const auto add = [](const std::wstring& name, const TextureOverride* section, uint32_t hash) {
        const size_t first = name.find(L'\\');
        const size_t last = name.rfind(L'\\');
        if (last > first)
            names->in_ns.push_back(
                { FoldedHash(std::wstring_view(name).substr(first + 1, last - first - 1)), &name, section, hash });
        names->tails.push_back({ FoldedHash(TailOf(name)), &name });
    };
    for (const auto& [hash, sections] : G->mTextureOverrideMap)
        for (const TextureOverride& section : sections) add(section.ini_section, &section, hash);
    for (const auto& [name, section] : explicitCommandListSections) add(name, nullptr, 0);
    std::ranges::sort(names->tails, {}, &SectionNames::Tail::key);
    std::ranges::sort(names->in_ns, {}, &SectionNames::InNs::key);
    names->tails.shrink_to_fit();
    names->in_ns.shrink_to_fit();
    return *names;
}

template <class F> void EachInNs(const wchar_t* ns, F f)
{
    const size_t n = wcslen(ns);
    for (const auto& s : std::ranges::equal_range(NamesNow().in_ns, FoldedHash(ns), {}, &SectionNames::InNs::key)) {
        const size_t first = s.name->find(L'\\');
        if (s.name->rfind(L'\\') - first - 1 == n && _wcsnicmp(s.name->c_str() + first + 1, ns, n) == 0) f(s);
    }
}
} // namespace

void ForEachSectionInNs(const wchar_t* ns, void (*cb)(const wchar_t* fq_section, void* user), void* user)
{
    if (!g_loaded || !ns || !*ns || !cb) return;
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    EachInNs(ns, [&](const SectionNames::InNs& s) { cb(s.name->c_str(), user); });
}

void ForEachSectionOfNs(const wchar_t* ns, const std::function<void(const TextureOverride&)>& tell)
{
    if (!g_loaded || !ns || !*ns) return;
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    EachInNs(ns, [&](const SectionNames::InNs& s) {
        if (s.section) tell(*s.section);
    });
}

void ForEachTextureHashInNs(const wchar_t* ns, void (*cb)(uint32_t hash, void* user), void* user)
{
    if (!g_loaded || !ns || !*ns || !cb) return;
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    EachInNs(ns, [&](const SectionNames::InNs& s) {
        if (s.section && !s.section->has_draw_context_match && !MiraPort::Refused(*s.section)) cb(s.hash, user);
    });
}

bool ResolveSection(const wchar_t* ns, const wchar_t* ns_hint2, const wchar_t* section, wchar_t* out, size_t out_chars)
{
    if (!out || !out_chars) return false;
    out[0] = 0;
    if (!g_loaded || !section || !*section) return false;

    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    const std::wstring sec = section;

    auto ends_with = [](std::wstring_view hay, std::wstring_view needle) {
        if (hay.size() < needle.size()) return false;
        return _wcsnicmp(hay.data() + (hay.size() - needle.size()), needle.data(), needle.size()) == 0;
    };

    if (ns && *ns) {
        std::wstring want = std::wstring(1, L'\\') + ns + std::wstring(1, L'\\') + sec;
        std::wstring hit_name;
        int matches = 0;
        for (const auto& s :
            std::ranges::equal_range(NamesNow().tails, FoldedHash(TailOf(want)), {}, &SectionNames::Tail::key)) {
            if (!ends_with(*s.name, want)) continue;
            ++matches;
            hit_name = *s.name;
        }
        if (matches == 1) {
            wcsncpy_s(out, out_chars, hit_name.c_str(), _TRUNCATE);
            return true;
        }
        if (matches > 1) {
            logger::write("PORT: section '%ls' is AMBIGUOUS under namespace '%ls' (%d matches) -- refusing "
                          "to guess; pass the full namespace",
                section, ns, matches);
            return false;
        }
    }
    if (ns_hint2 && *ns_hint2) {
        std::wstring hint = ns_hint2;
        for (auto& ch : hint)
            if (ch == L'/') ch = L'\\'; // their names use backslash separators
        const std::wstring tail = std::wstring(1, L'\\') + sec;
        std::wstring hit_name;
        int matches = 0;
        ForEachSectionName([&](std::wstring_view name) {
            if (!ends_with(name, tail)) return;
            std::wstring lower(name);
            for (auto& ch : lower) ch = LowerCase(ch);
            if (lower.find(hint) == std::wstring::npos) return;
            ++matches;
            hit_name = name;
        });
        if (matches == 1) {
            wcsncpy_s(out, out_chars, hit_name.c_str(), _TRUNCATE);
            return true;
        }
        if (matches > 1)
            logger::write("PORT: section '%ls' is AMBIGUOUS under path hint '%ls' (%d matches) -- refusing "
                          "to guess",
                section, ns_hint2, matches);
    }
    return false;
}

bool NamespaceForIni(const wchar_t* abs_ini_path, wchar_t* out, size_t out_chars)
{
    if (!out || !out_chars) return false;
    out[0] = 0;
    if (!g_loaded || !abs_ini_path || !*abs_ini_path) return false;
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    std::wstring ns;
    if (!PortIniNamespace(abs_ini_path, &ns)) return false;
    wcsncpy_s(out, out_chars, ns.c_str(), _TRUNCATE);
    return true;
}

static std::vector<std::wstring> IncludeRecursiveRoots(const std::wstring& d3dx_ini)
{
    std::vector<wchar_t> buf(4096);
    DWORD n = 0;
    for (;;) {
        n = GetPrivateProfileSectionW(L"Include", buf.data(), (DWORD)buf.size(), d3dx_ini.c_str());
        if (n + 2 < buf.size()) break;
        buf.resize(buf.size() * 2);
    }
    auto trim = [](std::wstring s) {
        const size_t a = s.find_first_not_of(L" \t");
        const size_t b = s.find_last_not_of(L" \t");
        return a == std::wstring::npos ? std::wstring() : s.substr(a, b - a + 1);
    };
    std::vector<std::wstring> roots;
    for (const wchar_t* p = buf.data(); p < buf.data() + n && *p; p += wcslen(p) + 1) {
        const std::wstring line(p);
        const size_t eq = line.find(L'=');
        if (eq == std::wstring::npos || trim(line.substr(0, eq)) != L"include_recursive") continue;
        std::wstring root = trim(line.substr(eq + 1));
        for (auto& ch : root)
            if (ch == L'/') ch = L'\\';
        while (!root.empty() && root.back() == L'\\') root.pop_back();
        if (!root.empty()) roots.push_back(root);
    }
    return roots;
}

void ForEachModIni(void (*cb)(const wchar_t*, const wchar_t*, const wchar_t*, void*), void* user)
{
    if (!g_loaded || !cb) return;
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    const std::wstring base = MigotoPort::MigotoDir();
    const std::vector<std::wstring> roots = IncludeRecursiveRoots(base + L"d3dx.ini");
    PortForEachIniFile([&](const std::wstring& rel, const std::wstring& ns) {
        std::wstring path = rel;
        for (auto& ch : path)
            if (ch == L'/') ch = L'\\';
        for (const auto& root : roots) {
            if (path.size() <= root.size() + 1 || path[root.size()] != L'\\' ||
                _wcsnicmp(path.c_str(), root.c_str(), root.size()) != 0)
                continue;
            cb((base + path).c_str(), ns.c_str(), (base + root).c_str(), user);
            return;
        }
    });
}

void ForEachTextureOverride(
    void (*cb)(uint32_t, const wchar_t*, bool, const wchar_t*, bool, void*), void* user, bool tell_assigns)
{
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    if (!g_loaded || !cb) return;
    std::unordered_map<uint32_t, std::wstring> folders; // by script
    for (auto& kv : G->mTextureOverrideMap) {
        for (TextureOverride& to : kv.second) {
            const bool ranged = (to.match_first_index.op != FuzzyMatchOp::ALWAYS);
            const auto [folder, added] = folders.try_emplace(to.tally.script);
            const std::wstring& script = MiraPort::ScriptPath(to); // none: a global section
            if (added && !script.empty())
                folder->second = MigotoPort::MigotoDir() + script.substr(0, script.find_last_of(L"\\/"));
            cb(kv.first, to.ini_section.c_str(), ranged, folder->second.c_str(),
                tell_assigns && TextureOverrideAssignsThis(&to), user);
        }
    }
}

void ForEachTextureRuleVar(void (*cb)(uint32_t hash, const wchar_t* fq, const float* var, void* user), void* user)
{
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    if (!g_loaded || !cb) return;
    for (auto& kv : G->mTextureOverrideMap) {
        for (TextureOverride& to : kv.second) {
            if (to.match_first_index.op != FuzzyMatchOp::ALWAYS || !TextureOverrideAssignsThis(&to)) continue;
            std::vector<const float*> vars;
            TextureOverrideReadVars(&to, vars);
            std::sort(vars.begin(), vars.end());
            vars.erase(std::unique(vars.begin(), vars.end()), vars.end());
            for (const float* v : vars) cb(kv.first, to.ini_section.c_str(), v, user);
        }
    }
}

bool TextureHashHasSections(uint32_t hash)
{
    return TextureOverrideHashKnown(hash);
}

} // namespace PortApi
// Is every command of `cl` one a skip section may hold (see ForEachSkipTextureOverride)? Counts the skips.
static bool SkipSectionBodyIsSafe(const CommandList* cl, int* skips)
{
    if (!cl) return true;
    for (const auto& c : cl->commands) {
        CommandListCommand* cmd = MigotoPort::g_command_observer.Unwrap(c.get());
        if (known_cast<SkipCommand*>(cmd)) {
            ++*skips;
            continue;
        }
        if (known_cast<AssignmentCommand*>(cmd) || known_cast<CommandPlaceholder*>(cmd)) continue;
        if (auto* ic = known_cast<IfCommand*>(cmd)) {
            if (SkipSectionBodyIsSafe(ic->true_commands_pre.get(), skips) &&
                SkipSectionBodyIsSafe(ic->true_commands_post.get(), skips) &&
                SkipSectionBodyIsSafe(ic->false_commands_pre.get(), skips) &&
                SkipSectionBodyIsSafe(ic->false_commands_post.get(), skips))
                continue;
            return false;
        }
        return false;
    }
    return true;
}
namespace PortApi {
static void ForEachSafeTextureOverride(void (*cb)(uint32_t, const wchar_t*, void*), void* user, bool need_skip)
{
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    if (!g_loaded || !cb) return;
    for (auto& kv : G->mTextureOverrideMap) {
        for (TextureOverride& to : kv.second) {
            if (to.match_first_index.op != FuzzyMatchOp::ALWAYS) continue; // ranged: a component's own section
            int skips = 0;
            int post_skips = 0;
            if (!SkipSectionBodyIsSafe(&to.command_list, &skips) || (need_skip && !skips)) continue;
            if (!SkipSectionBodyIsSafe(&to.post_command_list, &post_skips)) continue;
            cb(kv.first, to.ini_section.c_str(), user);
        }
    }
}
void ForEachSkipTextureOverride(void (*cb)(uint32_t, const wchar_t*, void*), void* user)
{
    ForEachSafeTextureOverride(cb, user, true);
}
void ForEachVarTextureOverride(void (*cb)(uint32_t, const wchar_t*, void*), void* user)
{
    ForEachSafeTextureOverride(cb, user, false);
}
} // namespace PortApi
