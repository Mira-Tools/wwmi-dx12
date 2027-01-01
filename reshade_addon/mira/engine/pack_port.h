#pragma once
// Single Mods switched off and on while the game goes on (Mira/PackSwitch.h and, in the engine's qaqr/docs/control.md,
// "pack"). The engine takes the sections of a Mod out of what it runs itself. The add-on finds meshes, textures and shape
// keys in tables of its own and is told here what the Mod of each section does now.
#include "Mira/PackSwitch.h"
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <unordered_set>
#include <vector>

struct ID3D12Resource;
struct TextureOverride;

namespace MiraPort {

using Mira::NoPack;
using Mira::Packs::Part; // On, Off, Rehearses, Leaves

// ---- Under the engine lock ----

// Another number whenever a Mod was switched, or is about to be.
inline unsigned PacksRevision()
{
    return Mira::Packs::Revision();
}
// How many folders there are, in the order of the control channel's `pack`.
uint32_t PackCount();
Part PartOf(const TextureOverride& section);
// Of the scripts with this namespace, or NoPack.
uint32_t PackOfNamespace(const wchar_t* ns);
// The hashes that sections of these packs name, one or more times.
void ForEachHashOf(const std::vector<bool>& packs, const std::function<void(uint32_t hash)>& tell);
// The textures that [Resource]s of switched off Mods hold and nobody else does.
std::unordered_set<ID3D12Resource*> TexturesOfPacksOff();
// ---- Any thread ----
// Has the sections that are about to come on choose their textures for these hashes, which has them loaded.
void AskForTextures(const std::unordered_set<uint32_t>& hashes);

// ---- What the add-on tells it (../packs.cpp) ----
// Whether the Mods that rehearse have their meshes and textures, and have gathered their skeletons with them.
bool PacksReady();

} // namespace MiraPort
