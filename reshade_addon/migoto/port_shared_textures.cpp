// port_api: one texture for the [Resource] sections whose files are the same byte for byte and that make the same of
// them. Each of them holds it as it would hold its own. To all that lowers, raises and lets go of textures (tex_gc,
// tex_budget, tex_replace) they are one texture that goes by the name of the first of them, so it is as sharp as the
// section on screen needs it that needs the most, and it goes when none of them is on screen.
#include "port_api_internal.h"
#include "globals.h"
#include "HackerDevice.h"
#include "CommandList.h"
#include "dx12_wrap.h"
#include "port_toggles.h"
#include "selection_watch.h"
#include "../core/d3d12_size.h"

#include <algorithm>
#include <array>
#include <map>
#include <unordered_map>

namespace PortApi {
namespace {
using Recipe = std::array<unsigned, 5>; // content, bind flags, misc flags, loader flags, longest side allowed

struct SharedTextures {
    std::map<Recipe, SharedTexture> all;
    std::unordered_map<const CustomResource*, SharedTexture*> of;
    unsigned generation = ~0u;
};

// Of this ini load, under the engine lock.
SharedTextures& Now()
{
    static SharedTextures s;
    if (s.generation != g_generation) {
        s.of.clear();
        s.all.clear();
        s.generation = g_generation;
    }
    return s;
}
} // namespace

bool HoldsItsFile(const CustomResource& r, unsigned bind, unsigned misc)
{
    // One that a list, a pool or a shader writes into holds more than its file.
    return !r.written_by_command_list && !r.pool && r.pool_index == -2 && bind == D3D11_BIND_SHADER_RESOURCE &&
        !(misc & ~D3D11_RESOURCE_MISC_TEXTURECUBE);
}

bool MayShareTexture(const CustomResource& r, unsigned bind, unsigned misc)
{
    return MigotoPort::g_share_textures && G->share_duplicate_resources && HoldsItsFile(r, bind, misc);
}

SharedTexture* SharedTextureOf(const CustomResource* r)
{
    SharedTextures& s = Now();
    const auto at = s.of.find(r);
    if (at == s.of.end()) return nullptr;
    SharedTexture* const with = at->second;
    bool held = false;
    bool one_of_them = true;
    std::erase_if(with->sections, [&](const CustomResource* o) {
        if (!o->resource) return false;
        if (o->resource == with->texture) {
            held = true;
            return false;
        }
        one_of_them &= o != r; // their loader gave it a texture of its own, for a compute shader say
        s.of.erase(o);
        return true;
    });
    if (!held) with->texture = nullptr;
    return one_of_them ? with : nullptr;
}

SharedTexture* JoinSharedTexture(CustomResource* r, const DeferredTexture& t, unsigned content)
{
    SharedTextures& s = Now();
    SharedTexture* const to = &s.all[{ content, t.bind_flags, t.misc_flags, t.dds_flags, t.limit }];
    SharedTexture*& of = s.of[r];
    if (of == to) return to;
    if (of) std::erase(of->sections, r);
    of = to;
    to->content = content;
    to->sections.push_back(r);
    return to;
}

bool TakeSharedTexture(CustomResource* r)
{
    const SharedTexture* const with = SharedTextureOf(r);
    if (!with || !with->texture || r->resource || r->view) return false;
    r->resource = with->texture;
    r->resource->AddRef();
    r->device = g_dev.GetPassThroughOrigDevice1();
    r->is_null = false;
    MigotoPort::g_selection_watch.BumpInputs();
    return true;
}

SharedTextureTotals SharedTexturesNow()
{
    SharedTextureTotals t;
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    if (!g_loaded) return t;
    for (const auto& [recipe, shared] : Now().all) {
        const auto holders = (unsigned)std::ranges::count_if(shared.sections,
            [&](const CustomResource* r) { return r->resource && r->resource == shared.texture; });
        if (holders < 2) continue;
        ++t.textures;
        t.sections += holders;
        const MigotoPort::WrapResource* const wr = MigotoPort::AsWrapResource(shared.texture);
        if (wr && wr->dx12) t.saved += (holders - 1) * D3D12AllocationBytes(wr->dx12);
    }
    return t;
}
} // namespace PortApi
