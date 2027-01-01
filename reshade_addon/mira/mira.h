#pragma once
// The add-on's side of the modules it shares with the Direct3D 11 runtime (the engine's Mira folder). Each has a file
// here that gives it what only Direct3D 12 knows; the hooks call it through this header, for one test while it is
// idle. qaqr/docs/mira.md lists the calls.
#include <atomic>
#include <cstdint>
#include <d3d12.h>
#include <reshade.hpp>
#include "engine/match_port.h"
#include "../hooks/command_list_registry.h"

struct SkU0Ident;
struct RootCbvBind;

namespace MiraDx12 {

// Where the add-on registers its events.
void RegisterEvents();
// Once a frame on the thread that steps, without the engine lock. First the stage gets the pose of the next picture, so
// that what the scripts and the camera read of a performance in PortApi::PresentPre is of that one.
void StepStage();
// Then, after the engine's [Present] list and its keys, everything else.
void Step();
// Instead of it, at every present, while the add-on is switched off.
void Pause();
// This code is about to be unloaded.
void Shutdown();
// The process ends as it should. From DllMain, when all other threads are gone: it may only tidy files up.
void ProcessExit();

// What a draw or dispatch of the game is looked at for in this frame, set by Step.
enum Watch : uint32_t { kWatchMeshes = 1, kWatchCamera = 2, kWatchStage = 4 };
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
extern std::atomic<uint64_t> g_open_meshes; // every draw of these is wanted: a bit for the address of each, 0 = none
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

// ---- camera_cbs.cpp: the picture through another camera (Mira/Camera.h) ----
// The constants bound for the draw or dispatch that is about to be recorded.
void LookAtConstants(reshade::api::command_list* cmd_list, bool compute);
void NotePipeline(uint32_t count, const reshade::api::pipeline_subobject* subobjects, reshade::api::pipeline pipeline);
void ForgetPipeline(reshade::api::pipeline pipeline);
void ForgetResource(ID3D12Resource* res);

// ---- camera_input.cpp: the keys and the mouse for the camera alone, while it flies ----
void RegisterInputEvents();

// ---- stage.cpp: characters that dance to motions (Mira/Stage.h), while kWatchStage is set ----
// The game has written the constants this draw has bound and is about to record it. What is bound here in place of the
// game's tables is what the Mods, the scripts and the game's own draw read.
void StageDraw(reshade::api::command_list* cmd_list, uint32_t index_count, uint32_t first_index, int32_t base_vertex);
// The game's own table where one of the stage is bound in its place, else `bound`. The copies of a character and its
// meshes for the distance are known by what is in these: dancing, copies would all look the same.
RootCbvBind StageBehind(reshade::api::command_list* cmd_list, const RootCbvBind& bound);
// A pipeline is gone.
void StageForget(reshade::api::pipeline pipeline);
// Around a dispatch of the game's shape key loader: before anything of the Mods runs for it, and after. `skipped`: the
// Mods dropped it. True from the second one: it was recorded there, so the game's own is dropped too.
void StageShapeKeys(reshade::api::command_list* cmd_list, const SkU0Ident& u0);
bool StageShapeKeysEnd(reshade::api::command_list* cmd_list, bool skipped, uint32_t x, uint32_t y, uint32_t z);

// Binds a buffer at a root parameter as if the game had: on the list and in what is written down about it. The
// resource is only read by the add-on's own looks at the constants; the card goes by the address.
void BindRootCbv(reshade::api::command_list* cmd_list, uint32_t param, const RootCbvBind& cb, bool compute = false);

// ---- The hot points ----

inline void BeforeDraw(reshade::api::command_list* cmd_list)
{
    if (g_watch.load(std::memory_order_relaxed) & kWatchCamera) LookAtConstants(cmd_list, false);
}
inline void BeforeDispatch(reshade::api::command_list* cmd_list)
{
    if (g_watch.load(std::memory_order_relaxed) & kWatchCamera) LookAtConstants(cmd_list, true);
}
inline void BeforeDrawIndexed(
    reshade::api::command_list* cmd_list, uint32_t index_count, uint32_t first_index, int32_t base_vertex)
{
    const uint32_t watch = g_watch.load(std::memory_order_relaxed);
    if (!watch) return;
    if (watch & kWatchCamera) LookAtConstants(cmd_list, false);
    if (watch & kWatchStage) StageDraw(cmd_list, index_count, first_index, base_vertex);
    const Mira::Match::Filter& wanted = Mira::Match::filter;
    if ((watch & kWatchMeshes) && wanted.watching() && g_command_lists.Gfx(cmd_list).skinned &&
        (wanted.passes({ first_index, index_count }) || wanted.followed.load(std::memory_order_relaxed) ||
            g_open_meshes.load(std::memory_order_relaxed)))
        NoteMeshDraw(cmd_list, index_count, first_index, base_vertex);
}
inline void BeforeShapeKeys(reshade::api::command_list* cmd_list, bool shape_keys, const SkU0Ident& u0)
{
    if (!shape_keys) return;
    NoteShapeKeys(cmd_list, u0);
    if (g_watch.load(std::memory_order_relaxed) & kWatchStage) StageShapeKeys(cmd_list, u0);
}
// Whether the game's dispatch is to be dropped.
inline bool AfterShapeKeys(
    reshade::api::command_list* cmd_list, bool shape_keys, bool skipped, uint32_t x, uint32_t y, uint32_t z)
{
    if (!shape_keys || !(g_watch.load(std::memory_order_relaxed) & kWatchStage)) return skipped;
    return StageShapeKeysEnd(cmd_list, skipped, x, y, z) || skipped;
}

} // namespace MiraDx12
