#pragma once
// The add-on's side of the modules it shares with the Direct3D 11 runtime (the engine's Mira folder). Each has a file
// here that gives it what only Direct3D 12 knows; the hooks call it through this header, for one test while it is
// idle. qaqr/docs/mira.md lists the calls.
#include <atomic>
#include <cstdint>
#include <d3d12.h>
#include <reshade.hpp>

namespace MiraDx12 {

// Once a frame on the thread that steps, after the engine's [Present] list and its keys, without the engine lock.
void Step();
// This code is about to be unloaded.
void Shutdown();

// ---- hide.cpp: the Mods out of the picture, the add-on and its state staying as they are ----
inline std::atomic<bool> g_hidden{ false };
inline bool Hidden()
{
    return g_hidden.load(std::memory_order_relaxed);
}
// A game texture put into a slot meanwhile: it gets its mod texture when the Mods come back. Returns false.
bool NotePlaced(uint64_t heap, uint32_t slot, ID3D12Resource* res);

} // namespace MiraDx12
