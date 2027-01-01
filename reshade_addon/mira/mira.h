#pragma once
// The add-on's side of the modules it shares with the Direct3D 11 runtime (the engine's Mira folder). Each has a file
// here that gives it what only Direct3D 12 knows; the hooks call it through this header, for one test while it is
// idle. qaqr/docs/mira.md lists the calls.
#include <atomic>
#include <cstdint>
#include <d3d12.h>
#include <reshade.hpp>
#include "engine/match_port.h"

struct SkU0Ident;

namespace MiraDx12 {

// Once a frame on the thread that steps, after the engine's [Present] list and its keys, without the engine lock.
void Step();
// This code is about to be unloaded.
void Shutdown();

// What a draw of the game is looked at for in this frame, set by Step.
enum Watch : uint32_t { kWatchMeshes = 1 };
inline std::atomic<uint32_t> g_watch{ 0 };

// ---- hide.cpp: the Mods out of the picture, the add-on and its state staying as they are ----
inline std::atomic<bool> g_hidden{ false };
inline bool Hidden()
{
    return g_hidden.load(std::memory_order_relaxed);
}
// A game texture put into a slot meanwhile: it gets its mod texture when the Mods come back. Returns false.
bool NotePlaced(uint64_t heap, uint32_t slot, ID3D12Resource* res);

// ---- match_draws.cpp: the meshes of scripts found again after a game update (Mira/Match.h) ----
extern std::atomic<uint32_t> g_open_meshes; // every draw is wanted while there is one
void NoteMeshDraw(
    reshade::api::command_list* cmd_list, uint32_t index_count, uint32_t first_index, int32_t base_vertex);
// A dispatch of the game's shape key loader, its output buffer resolved.
void NoteShapeKeys(reshade::api::command_list* cmd_list, const SkU0Ident& u0);
void ForgetMeshes(uint64_t va, uint64_t bytes);
// Copies for the processor in the present pass's own list.
void RecordReads(ID3D12GraphicsCommandList* cl);
void ReadsSubmitted(ID3D12Fence* fence, uint64_t value);
void ReadsDropped();
// A mesh's hash as the scripts have it.
using MiraPort::IniHash;

// ---- The hot points ----

inline void BeforeDrawIndexed(
    reshade::api::command_list* cmd_list, uint32_t index_count, uint32_t first_index, int32_t base_vertex)
{
    if (!g_watch.load(std::memory_order_relaxed)) return;
    const Mira::Match::Filter& wanted = Mira::Match::filter;
    if (wanted.watching() &&
        (wanted.passes({ first_index, index_count }) || wanted.followed.load(std::memory_order_relaxed) ||
            g_open_meshes.load(std::memory_order_relaxed)))
        NoteMeshDraw(cmd_list, index_count, first_index, base_vertex);
}

} // namespace MiraDx12
