// See engine_frame.h.
#include "engine_frame.h"
#include "match_port.h"
#include "media_port.h"
#include "globals.h"
#include "HackerDevice.h"
#include "HackerContext.h"
#include "Mira/Camera.h"
#include "Mira/Scripts.h"
#include "../../migoto/frame_analysis_engine.h"
#include "../../migoto/port_api_internal.h"

namespace MiraPort {

void FrameBegin()
{
    Mira::Scripts::FrameBegin(&PortApi::g_dev);
}

void FrameInput()
{
    Mira::Scripts::FrameInput(&PortApi::g_dev);
    // A reload may wait for the card to be done with the Mods, but the camera reads its settings once.
    static bool s_waiting = false;
    const bool reload = G->gReloadConfigPending && !s_waiting;
    s_waiting = G->gReloadConfigPending;
    Mira::Camera::Frame(reload, G->mResolutionInfo.width, G->mResolutionInfo.height);
}

void FrameEnd()
{
    Mira::Scripts::FrameEnd();
    MediaFrame();
    MatchFrame();
}

void Shutdown()
{
    const PortApi::EngineScope engine;
    Mira::Scripts::Shutdown();
}

bool ModsHidden()
{
    return PortApi::g_loaded && !G->fix_enabled;
}

} // namespace MiraPort
