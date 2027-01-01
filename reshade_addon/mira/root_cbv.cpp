// See mira.h.
#include "mira.h"
#include "../hooks/command_list_registry.h"

namespace MiraDx12 {

void BindRootCbv(reshade::api::command_list* cmd_list, uint32_t param, const RootCbvBind& cb, bool compute)
{
    CmdBlock* const b = g_command_lists.Block(cmd_list);
    if (!b || param >= 64) return;
    b->cbv.binds[param] = cb;
    CmdRootArgs& root = compute ? b->cmp_root : b->gfx_root;
    root.kind[param] = CmdRootArgs::kCbv;
    root.value[param] = cb.va;
    auto* const cl = reinterpret_cast<ID3D12GraphicsCommandList*>(cmd_list->get_native());
    if (compute)
        cl->SetComputeRootConstantBufferView(param, cb.va);
    else
        cl->SetGraphicsRootConstantBufferView(param, cb.va);
}

} // namespace MiraDx12
