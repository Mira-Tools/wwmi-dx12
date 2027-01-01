// What the engine's Mira modules are told about the program that runs them (Mira/Host.h); HostD3D11.cpp of the
// Direct3D 11 runtime is the other one.
#include "Mira/Host.h"
#include "globals.h"
#include "IniHandler.h"

namespace MiraDx12 {
extern const char* const kVersion; // mira.cpp
}

const Mira::Host& Mira::GetHost()
{
    static const Host host{
        MiraDx12::kVersion,
        [] { return G->gConfigInitialized && G->constants_run; },
        [] { return double(G->gSystemTickCount - G->ticks_at_launch) / 1'000'000.0; },
        [] { return G->frame_no; },
        [] { FlagConfigReload(nullptr, nullptr); },
        [](bool hidden) { G->fix_enabled = !hidden; },
    };
    return host;
}
