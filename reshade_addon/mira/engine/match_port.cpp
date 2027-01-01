// See match_port.h. Mira/Match.cpp is part of this file: what it keeps to itself is what a draw of the add-on has to
// go to.

#include "Mira/MatchMesh.h"

namespace Mira::Match {
// Match.cpp empties it whenever its rules start over, as what was asked for the ones before is of no use to them. It is
// never filled here, but the add-on has reads of its own under way.
struct RestartedReader : MeshReader {
    std::atomic<unsigned> starts{ 0 };
    void clear()
    {
        MeshReader::clear();
        starts.fetch_add(1, std::memory_order_release);
    }
};
}

// The checks that scripts do on Direct3D 12 see stand-ins for the game's buffers, whose hashes are made up where the
// add-on did not know better. Nothing may be learnt from them, so Match.cpp's own look at a draw stays unused.
#define Observe ObserveD3D11
#define MeshReader RestartedReader
#include "Mira/Match.cpp"
#undef MeshReader
#undef Observe

#include "match_port.h"
#include "../../migoto/dx12_input_layout.h"
#include "../../migoto/frame_analysis_engine.h"
#include "../../migoto/port_api_internal.h"

namespace Mira::Match {
void Observe(const ResourceCopyTarget&, CommandListState*, ID3D11Resource*) {}
}

namespace MiraPort {

using namespace Mira::Match;

std::atomic<const Names*> g_names{ nullptr };

namespace {
// Hashes noted since the last frame. A full neighbourhood drops one: it is noted again the next time.
constexpr size_t kNoted = 1024;
std::array<std::atomic<uint32_t>, kNoted> g_noted;
std::atomic<bool> g_any_noted{ false };

std::vector<uint32_t> g_mesh_hashes; // of sections that name an index range; under the engine lock
unsigned g_gen = ~0u; // of the scripts they are from
unsigned g_saves = 0; // Match.cpp saves whenever a mesh got or lost a hash
unsigned g_starts = 0;
bool g_watching = false;
constexpr uint32_t kLookAgain = 600; // frames, should a save not have begun

void ReadNames()
{
    auto names = std::make_unique<Names>();
    for (const uint32_t ini : g_mesh_hashes) {
        const uint32_t raw = rules.target(ini);
        if (!raw) continue;
        names->meshes.push_back({ raw, ini });
        for (const TextureOverride& section : G->mTextureOverrideMap[ini]) {
            if (rules.state(ini, section.tally.script).remapped) continue;
            names->refused.push_back(&section);
            names->refused_ns.emplace_back(ini, NamespaceOf(section.ini_section));
        }
    }
    // A draw under way may still read the last one. They are few and small.
    static std::vector<std::unique_ptr<const Names>> s_kept;
    const Names* const was = g_names.load(std::memory_order_relaxed);
    if (names->meshes.empty() && !was) return;
    if (names->meshes.empty()) {
        g_names.store(nullptr, std::memory_order_release);
        return;
    }
    s_kept.push_back(std::move(names));
    g_names.store(s_kept.back().get(), std::memory_order_release);
}

void CountNoted()
{
    if (!g_any_noted.load(std::memory_order_relaxed) || !g_any_noted.exchange(false)) return;
    for (std::atomic<uint32_t>& slot : g_noted) {
        const uint32_t hash = slot.load(std::memory_order_relaxed) ? slot.exchange(0) : 0;
        if (!hash) continue;
        const auto found = G->mTextureOverrideMap.find(hash);
        if (found == G->mTextureOverrideMap.end()) continue;
        SeenAs(hash);
        for (TextureOverride& section : found->second)
            if (!section.has_draw_context_match) section.tally.hit(G->frame_no);
    }
}
} // namespace

std::wstring NamespaceOf(const std::wstring& section)
{
    const size_t a = section.find(L'\\');
    const size_t b = section.rfind(L'\\');
    return a == section.npos || b <= a ? std::wstring() : section.substr(a + 1, b - a - 1);
}

const std::wstring& ScriptPath(const TextureOverride& section)
{
    static const std::wstring none;
    return section.tally.script < engine.scripts.size() ? engine.scripts[section.tally.script] : none;
}

uint32_t IniHashSlow(const Names& names, uint32_t raw)
{
    for (const Renamed& m : names.meshes)
        if (m.raw == raw) return m.ini;
    return raw;
}

void SeenAs(uint32_t ini_hash)
{
    const Names* const n = g_names.load(std::memory_order_acquire);
    if (!n || std::ranges::find(n->meshes, ini_hash, &Renamed::ini) == n->meshes.end()) Seen(ini_hash);
}

bool Follows(uint32_t ini_hash, const std::wstring& ns)
{
    const Names* const n = g_names.load(std::memory_order_acquire);
    return !n || std::ranges::none_of(n->refused_ns, [&](const auto& r) {
        return r.first == ini_hash && !_wcsicmp(r.second.c_str(), ns.c_str());
    });
}

bool Refused(const TextureOverride& section)
{
    const Names* const n = g_names.load(std::memory_order_acquire);
    return n && std::ranges::find(n->refused, &section) != n->refused.end();
}

unsigned MatchStarts()
{
    return reader.starts.load(std::memory_order_acquire);
}

bool Wanted(Segment segment, const void* buffer)
{
    const Rules::Slot* const slot = rules.find(segment);
    return (slot && !rules.asked(*slot, buffer)) || rules.followed(buffer);
}

std::vector<Segment> Drawn(uint32_t raw_hash, Segment segment, const void* buffer, uint64_t indices)
{
    if (Rules::Slot* const slot = rules.find(segment)) rules.ask(*slot, buffer);
    // The scripts' own mesh is in the game. The rules want nothing of it but to compare its bones, for a few.
    if (PortApi::TextureOverrideHashKnown(raw_hash)) Seen(raw_hash);
    return rules.draw({ raw_hash, segment, buffer, indices }) ? rules.wanted_bones(raw_hash) : std::vector<Segment>();
}

void Bones(unsigned start, uint32_t raw_hash, std::span<const uint32_t> counts)
{
    if (start == MatchStarts()) rules.bones(raw_hash, counts);
}

bool WantsShapes(uint32_t hash)
{
    return filter.shapes.load(std::memory_order_relaxed) && hash && rules.wants_shape(hash);
}

void Shapes(uint32_t hash, const uint32_t (*rows)[4])
{
    rules.shape(hash, { rows[0][0] + rows[0][1] + rows[0][2] + rows[0][3], rows[kShapeRows - 1][1] });
}

std::vector<BlendIndices> BlendOf(unsigned long long pipeline)
{
    HackerInputLayout* const layout = MigotoPort::HackerInputLayoutOf(pipeline);
    if (!layout) return {};
    std::vector<BlendIndices> out = blend_indices(layout->GetElements(), layout->GetElementCount());
    layout->Release();
    return out;
}

void NoteHash(uint32_t ini_hash)
{
    if (!ini_hash) return;
    const size_t at = (ini_hash * 0x9e3779b1u) >> 22;
    for (size_t i = 0; i < 8; ++i) {
        std::atomic<uint32_t>& slot = g_noted[(at + i) % kNoted];
        uint32_t held = slot.load(std::memory_order_relaxed);
        if (held == ini_hash) return;
        if (held || !slot.compare_exchange_strong(held, ini_hash)) {
            if (held == ini_hash) return;
            continue;
        }
        g_any_noted.store(true);
        return;
    }
}

void MatchFrame()
{
    CountNoted();
    FrameEnd(&PortApi::g_ctx);
    const unsigned gen = PortApi::LoadGeneration();
    if (gen != g_gen) {
        g_gen = gen;
        g_saves = saves - 1;
        g_mesh_hashes.clear();
        for (const auto& [hash, sections] : G->mTextureOverrideMap)
            if (std::ranges::any_of(sections, names_mesh)) g_mesh_hashes.push_back(hash);
    }
    const bool watching = filter.watching();
    if (g_saves == saves && g_starts == MatchStarts() && g_watching == watching &&
        !(watching && G->frame_no % kLookAgain == 0))
        return;
    g_saves = saves;
    g_starts = MatchStarts();
    g_watching = watching;
    ReadNames();
}

} // namespace MiraPort
