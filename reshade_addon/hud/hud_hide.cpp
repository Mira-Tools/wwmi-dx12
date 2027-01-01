// See hud_hide.h.
#include "hud_hide.h"
#include "../hooks/command_list_registry.h"
#include "../hooks/pipeline_registry.h"
#include "../present/frame_sync.h"
#include <algorithm>
#include <cstring>
#include <string>

using namespace reshade::api;

namespace {
const input_element* Attribute(const input_element* layout, uint32_t n, uint32_t index)
{
    for (uint32_t i = 0; i < n; ++i)
        if (layout[i].semantic && std::strcmp(layout[i].semantic, "ATTRIBUTE") == 0 && layout[i].semantic_index == index)
            return &layout[i];
    return nullptr;
}

// FSlateVertex: four texture coordinates, two for the material, the position, the colour, all in one stream.
bool SlateVertices(const input_element* layout, uint32_t n)
{
    const input_element* const uv = Attribute(layout, n, 0);
    const input_element* const material = Attribute(layout, n, 1);
    const input_element* const position = Attribute(layout, n, 2);
    const input_element* const colour = Attribute(layout, n, 3);
    if (!uv || !material || !position || !colour) return false;
    return uv->format == format::r32g32b32a32_float && uv->offset == 0 && material->format == format::r32g32_float &&
        material->offset == 16 && position->format == format::r32g32_float && position->offset == 24 &&
        (colour->format == format::b8g8r8a8_unorm || colour->format == format::r8g8b8a8_unorm) && colour->offset == 32 &&
        colour->buffer_binding == uv->buffer_binding;
}
} // namespace

bool HudHide::DrawsUi(const input_element* layout, uint32_t layout_count, const DxilShape* ps)
{
    if (!ps || ps->outputs.size() != 1 || ps->outputs[0] != "SV_Target0" || ps->other_resources) return false;
    if (layout && SlateVertices(layout, layout_count)) return true;
    unsigned needed = 0;
    for (const std::string& in : ps->inputs) {
        if (in == "COLOR0" || in == "SV_Position0" || in == "TEXCOORD0" || in == "TEXCOORD10_centroid0" ||
            in == "TEXCOORD11_centroid0")
            ++needed;
        else if (in != "SV_IsFrontFace0" && in != "TEXCOORD1")
            return false;
    }
    return needed == 5;
}

bool HudHide::Drops(command_list* cmd_list) const
{
    if (!g_pipelines.DrawsUi(g_command_lists.Gfx(cmd_list).gfx_pso)) return false;
    const CmdRT& rt = g_command_lists.Rt(cmd_list);
    if (!rt.valid || rt.rtv_count != 1 || rt.has_dsv || !rt.rtv[0]) return false;
    device* const dev = cmd_list->get_device();
    const resource res = dev->get_resource_from_view({ rt.rtv[0] });
    if (!res.handle) return false;
    const D3D12_RESOURCE_DESC d = reinterpret_cast<ID3D12Resource*>(res.handle)->GetDesc();
    return d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        d.Width == g_frames.bb_width.load(std::memory_order_relaxed) &&
        d.Height == g_frames.bb_height.load(std::memory_order_relaxed);
}
