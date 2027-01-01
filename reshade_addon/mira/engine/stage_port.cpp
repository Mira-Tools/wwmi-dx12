// See stage_port.h.
#include "stage_port.h"
#include "globals.h"
#include "HackerDevice.h"
#include "vkeys.h"
#include "../../migoto/dx12_input_layout.h"

namespace MiraPort {

Mira::StageVertices StageVerticesOf(unsigned long long pipeline)
{
    HackerInputLayout* const layout = MigotoPort::HackerInputLayoutOf(pipeline);
    if (!layout) return {};
    Mira::StageVertices out = Mira::stage_vertices(layout->GetElements(), layout->GetElementCount());
    layout->Release();
    return out;
}

int StageKey(std::string_view name)
{
    const std::wstring wide(name.begin(), name.end());
    const int key = ParseVKey(wide.c_str());
    return key > 0 && key < 256 ? key : 0;
}

} // namespace MiraPort
