// See mira.h.
#include "mira_parts.h"
#include "engine/engine_frame.h"
#include "engine/media_port.h"
#include "../addon/addon.h"
#include "../build_stamp.h"
#include "../core/vram_ledger.h"
#include "../instrumentation/vram_meter.h"
#include "../mods/mod_set.h"
#include "../present/frame_sync.h"
#include "../rabbitfx/decensor_rest.h"
#include "Mira/Camera.h"
#include "Mira/Control.h"
#include "Mira/PerfCommand.h"
#include "Mira/SettingsFiles.h"
#include "Mira/game/Features.h"
#include "Mira/unreal/Runtime.h"

namespace MiraDx12 {

extern const char* const kVersion; // for the engine's host.cpp
const char* const kVersion = WWMI_VERSION;

namespace {
// What is this add-on's own, for a client that found "dx12" among the features.
std::optional<std::string> Dx12Reply(const Mira::Control::Call& call)
{
    if (!call.args.empty()) return Mira::Control::error_reply(call.id, Mira::Control::Error::Malformed);
    auto w = Mira::Control::reply_head(call.id, true);
    w.field("build", WWMI_VERSION " " WWMI_BUILD_SHA)
        .field("frameGeneration", g_frames.frame_end_armed.load(std::memory_order_relaxed))
        .field("rayTracing", g_addon.rt_blocked.load())
        .field("meshMods", (uint32_t)Mods().Count())
        .field("components", (uint32_t)Comps().Count());
    return w.close('}').take();
}

// The card's numbers for `perf` (Mira/PerfCommand.h). The engine has its own from the loader of files it uses.
Mira::Perf::Memory ReadMemory()
{
    VramReading now;
    if (!g_vram.Read(&now)) return {};
    const VramLedger::Totals own = VramLedger::Now();
    return { now.used, now.budget, own.video[(int)VramKind::ModTexture] + own.video[(int)VramKind::ModBuffer] };
}

uint32_t g_stage_watch = 0;
} // namespace

void StepStage()
{
    g_stage_watch = StageStep();
}

void Step()
{
    static const bool s_told = [] {
        Mira::Perf::read_memory = ReadMemory;
        if (!Mira::Game::added) logger::write("The features that change the game's objects are not there");
        // It comes along with the engine's loader of files, which the add-on gives its textures without.
        std::erase_if(Mira::SettingsFiles::Modules(), [](const auto& module) { return module->name == "video"; });
        Mira::Control::add_feature("dx12");
        return Mira::Control::add_command("dx12", Dx12Reply);
    }();
    (void)s_told;
    HideStep();
    PacksStep();
    MatchStep();
    InputStep();
    const Mira::Camera::Fade fade = Mira::Camera::FadeWanted();
    g_fade_now.store(fade == Mira::Camera::Fade::Cleared ? kClearFade : 0, std::memory_order_relaxed);
    g_fade_watched.store(fade != Mira::Camera::Fade::Game ? kClearFade : 0, std::memory_order_relaxed);
    const uint32_t meshes = Mira::Match::filter.watching() ? kWatchMeshes : 0u;
    g_watch.store(meshes | CameraStep() | g_stage_watch, std::memory_order_relaxed);
}

void Pause()
{
    MiraPort::MediaPause();
}

void Shutdown()
{
    StageShutdown();
    MiraPort::Shutdown();
}

void ProcessExit()
{
    Mira::Unreal::Exit();
}

} // namespace MiraDx12

void ReportNearFade(unsigned cleared, unsigned left)
{
    Mira::Camera::ReportFade(cleared, left);
}
