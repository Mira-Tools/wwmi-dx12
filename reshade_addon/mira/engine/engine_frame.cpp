// See engine_frame.h.
#include "engine_frame.h"
#include "match_port.h"
#include "globals.h"
#include "HackerDevice.h"
#include "HackerContext.h"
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
}

void FrameEnd()
{
    Mira::Scripts::FrameEnd();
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
