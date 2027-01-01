// Characters that dance to motions (Mira/Stage.h, the engine's qaqr/docs/motion.md): there is no stage on Direct3D 12
// yet, and a tool that asks for one is told so. Everything the rest of the add-on calls for it is here. What is to
// replace this file finds in qaqr/docs/mira.md, "Stage", when each of these runs and what may be done in it; it takes
// engine/commands_port.cpp along, which keeps `motion` from the features of the control channel.
#include "mira_parts.h"
#include "../hooks/command_list_registry.h"
#include "Mira/Stage.h"
#include "Mira/StageHost.h"
#include "Mira/stage/director.h"

namespace Mira {
mira::stage::Director* Stage()
{
    return nullptr;
}
mira::stage::Reply StageCommand(std::span<const std::string>)
{
    return { {}, "not_ready" };
}
void StageReload() {}
} // namespace Mira

namespace MiraDx12 {

uint32_t StageStep()
{
    return 0;
}
void StageShutdown() {}
void StageDraw(reshade::api::command_list*, uint32_t, uint32_t, int32_t) {}
void StageShapeKeys(reshade::api::command_list*, const SkU0Ident&) {}
bool StageShapeKeysEnd(reshade::api::command_list*, bool, uint32_t, uint32_t, uint32_t)
{
    return false;
}

} // namespace MiraDx12
