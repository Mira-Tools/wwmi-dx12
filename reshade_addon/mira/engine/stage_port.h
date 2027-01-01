#pragma once
// What the stage (Mira/Stage.h) asks of the engine on Direct3D 12.
#include "Mira/StageVertices.h"
#include <string_view>

namespace MiraPort {

// Where the vertices of this pipeline are and what they hang on.
Mira::StageVertices StageVerticesOf(unsigned long long pipeline);
// The virtual key of a name as d3dx.ini has it, 0 if there is none.
int StageKey(std::string_view name);

} // namespace MiraPort
