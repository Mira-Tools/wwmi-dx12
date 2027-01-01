#pragma once
// The matches of [TextureOverride] sections and the meshes that go by a new hash (Mira/Match.h, qaqr/docs/match.md)
// for a host whose sections mostly do not run through the engine's own checks. On Direct3D 12 the add-on tells which
// mesh a draw is and runs its sections itself, so the draws the rules look at come from there too.
#include "Mira/MatchMesh.h" // Segment, Draw, Filter, BlendIndices
#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

struct TextureOverride;

namespace Mira::Match {
extern Filter filter;
}

namespace MiraPort {

using Mira::Match::BlendIndices;
using Mira::Match::Segment;

// ---- Any thread ----

// A mesh that the sections of another hash go by has that hash for the whole add-on, so that every table that is keyed
// by it finds it.
struct Renamed {
    uint32_t raw; // the mesh's own
    uint32_t ini; // what the scripts call it
};
struct Names {
    std::vector<Renamed> meshes;
    // Scripts under the same hash are judged one by one: the sections of those that are not to have the mesh,
    // and their namespaces.
    std::vector<const TextureOverride*> refused;
    std::vector<std::pair<uint32_t, std::wstring>> refused_ns; // ini hash, namespace
};
extern std::atomic<const Names*> g_names; // null while every mesh has the hash it always had
uint32_t IniHashSlow(const Names& names, uint32_t raw);
inline uint32_t IniHash(uint32_t raw)
{
    const Names* const n = g_names.load(std::memory_order_acquire);
    return n ? IniHashSlow(*n, raw) : raw;
}
// A resource was recognised by this hash. Not by its own, if a mesh goes by it: that one would be back in the game.
void SeenAs(uint32_t ini_hash);
// Whether the sections this namespace has under the hash are to run for the mesh that goes by it.
bool Follows(uint32_t ini_hash, const std::wstring& ns);
bool Refused(const TextureOverride& section);

// The script a section is from, below the engine's folder; empty for d3dx.ini. Until the next load.
const std::wstring& ScriptPath(const TextureOverride& section);
// Of "<kind>\<namespace>\<name>".
std::wstring NamespaceOf(const std::wstring& section);

// How often the rules started over: with every load of the scripts, when a tool has what they found forgotten
// (`matches forget`) and when their settings change. What was asked for before that is not to be answered any more.
unsigned MatchStarts();
// A draw of these indices, from the vertex buffer at this address, may tell the rules something new. After
// Mira::Match::filter let it pass.
bool Wanted(Segment segment, const void* buffer);
// What it told: the mesh's own hash, and the indices its index buffer has, or 0. Returns the segments whose bones are
// to be counted now, for Bones().
std::vector<Segment> Drawn(uint32_t raw_hash, Segment segment, const void* buffer, uint64_t indices);
// The highest bone of each segment plus one, or nothing if they could not be read. `start` is MatchStarts() from before
// Wanted().
void Bones(unsigned start, uint32_t raw_hash, std::span<const uint32_t> counts);
// A dispatch of the game's shape key loader into the buffer this is the hash of, with its constants.
inline constexpr uint32_t kShapeRows = 66;
bool WantsShapes(uint32_t hash);
void Shapes(uint32_t hash, const uint32_t (*rows)[4]);
// Where the vertices of this pipeline keep their bones; empty when it has none.
std::vector<BlendIndices> BlendOf(unsigned long long pipeline);

// A game texture or buffer was recognised by this hash, which sections name, in this frame. No lock.
void NoteHash(uint32_t ini_hash);

// ---- Once a frame, under the engine lock ----
void MatchFrame();

} // namespace MiraPort
