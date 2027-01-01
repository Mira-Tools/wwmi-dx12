// See pack_port.h. The part of switching Mods that knows the add-on's Direct3D 11 state; Packs11.cpp of the Direct3D 11
// runtime is the other one.
#include "pack_port.h"
#include "globals.h"
#include "CommandList.h"
#include "HackerDevice.h"
#include "HackerContext.h"
#include "Mira/Scripts.h"
#include "../../migoto/dx12_pipeline.h"
#include "../../migoto/dx12_wrap.h"
#include "../../migoto/frame_analysis_engine.h"
#include "../../migoto/port_api_internal.h"
#include <memory>

namespace MiraPort {
namespace {
using MigotoPort::PipeState;

// f(slot) for every object that the state holds.
template <class F> void EachObject(PipeState& st, F&& f)
{
    for (auto& s : st.shader) f(s);
    for (auto& stage : st.cb)
        for (auto& b : stage) f(b);
    for (auto& stage : st.srv)
        for (auto& v : stage) f(v);
    for (auto& stage : st.samp)
        for (auto& s : stage) f(s);
    for (auto& v : st.uav) f(v);
    for (auto& v : st.rtv) f(v);
    f(st.dsv);
    for (auto& b : st.vb) f(b);
    f(st.ib);
    f(st.layout);
    f(st.blend);
    f(st.depth);
    f(st.raster);
}

// Everything that lists have bound, with the write counters by which a draw tells it from what the game has.
class Bindings {
public:
    Bindings()
        : was_(MigotoPort::State())
    {
        EachObject(was_, [](auto* object) {
            if (object) object->AddRef();
        });
    }
    void PutBack()
    {
        std::swap(was_, MigotoPort::State());
        EachObject(was_, [](auto*& object) {
            if (object) std::exchange(object, nullptr)->Release();
        });
    }

private:
    PipeState was_;
};

// What the sections of a Mod do before it is there: they compute, and nothing of what they bind, draw or skip is left.
// Each section is given what the game has bound, so a leaving Mod that ran before does not matter (Host::witness).
void Rehearse(CommandListState* state, const std::function<void()>& run)
{
    bool& rehearsing = Mira::Packs::rehearsing;
    if (rehearsing) return run();
    SettleBindings(state);
    const auto before = std::make_unique<Bindings>();
    DrawCallInfo none;
    DrawCallInfo* const call = state->call_info;
    if (!call) state->call_info = &none;
    const DrawCallInfo was = *state->call_info;
    const bool aborted = state->aborted;
    const auto layouts = state->input_layout_overrides;
    const auto params = G->iniParams;
    ID3D11Resource* const chosen = state->resource ? *state->resource : nullptr;

    state->call_info->hunting_skip = true;
    rehearsing = true;
    run();
    SettleBindings(state); // what is still pending goes nowhere either
    rehearsing = false;

    *state->call_info = was;
    state->call_info = call;
    state->aborted = aborted;
    state->input_layout_overrides = layouts;
    if (state->resource) *state->resource = chosen;
    G->iniParams = params;
    state->update_params = true;
    before->PutBack();
}

// Whether a bound object is one of these resources, or a view of one.
template <class Bound> bool IsIn(Bound* bound, const std::unordered_set<ID3D11Resource*>& of)
{
    if (!bound) return false;
    if constexpr (std::is_base_of_v<ID3D11Resource, Bound>) {
        return of.contains(bound);
    } else {
        ID3D11Resource* resource = nullptr;
        bound->GetResource(&resource);
        const bool in = of.contains(resource);
        if (resource) resource->Release();
        return in;
    }
}

// Between two frames, when nothing is bound on a list yet.
void Unbind(HackerDevice*, std::span<ID3D11Resource* const> resources)
{
    std::unordered_set<ID3D11Resource*> gone(resources.begin(), resources.end());
    std::erase_if(gone, [](ID3D11Resource* r) { // a script can also hold on to what belongs to the game
        const MigotoPort::WrapResource* const w = MigotoPort::AsWrapResource(r);
        return !w || w->foreign;
    });
    if (gone.empty()) return;
    EndSlotCacheScope(&PortApi::g_ctx);
    PipeState& st = MigotoPort::State();
    const auto take_out = [&](auto& slot) {
        if (IsIn(slot, gone)) std::exchange(slot, nullptr)->Release();
    };
    for (auto& stage : st.cb)
        for (auto& b : stage) take_out(b);
    for (auto& stage : st.srv)
        for (auto& v : stage) take_out(v);
    for (auto& v : st.uav) take_out(v);
    for (auto& v : st.rtv) take_out(v);
    take_out(st.dsv);
    for (size_t i = 0; i < std::size(st.vb); ++i) {
        take_out(st.vb[i]);
        if (!st.vb[i]) st.shim_vb[i] = {};
    }
    take_out(st.ib);
}

const bool s_known = [] {
    Mira::Packs::host = { .rehearse = Rehearse, .unbind = Unbind, .shaders = PortApi::ShaderRegexSwitched,
        .ready = PacksReady };
    return true;
}();

uint32_t PackOf(const CommandList& list)
{
    return Mira::Scripts::PackOf(list.script);
}
} // namespace

uint32_t PackCount()
{
    return Mira::Packs::Count();
}

Part PartOf(const TextureOverride& section)
{
    return Mira::Packs::PartOf(PackOf(section.command_list));
}

uint32_t PackOfNamespace(const wchar_t* ns)
{
    uint32_t pack = NoPack;
    PortApi::ForEachSectionOfNs(ns, [&](const TextureOverride& section) {
        if (pack == NoPack) pack = PackOf(section.command_list);
    });
    return pack;
}

void ForEachHashOf(const std::vector<bool>& packs, const std::function<void(uint32_t hash)>& tell)
{
    for (const auto& [hash, sections] : G->mTextureOverrideMap)
        for (const TextureOverride& section : sections)
            if (const uint32_t pack = PackOf(section.command_list); pack < packs.size() && packs[pack]) tell(hash);
}

std::unordered_set<ID3D12Resource*> TexturesOfPacksOff()
{
    std::unordered_set<ID3D12Resource*> off;
    std::unordered_set<ID3D12Resource*> on;
    for (const auto& [name, resource] : customResources) {
        const MigotoPort::WrapResource* const w =
            resource.resource ? MigotoPort::AsWrapResource(resource.resource) : nullptr;
        if (!w || !w->dx12 || w->foreign || w->dx12->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) continue;
        (Mira::Packs::PartOf(Mira::Scripts::PackOf(resource.script)) == Part::Off ? off : on).insert(w->dx12);
    }
    std::erase_if(off, [&](ID3D12Resource* res) { return on.contains(res); });
    return off;
}

void AskForTextures(const std::unordered_set<uint32_t>& hashes)
{
    const PortApi::EngineScope engine;
    PortApi::EngineValues before; // they run in no draw, so nothing of what they set is to stay
    before.Take();
    for (const uint32_t hash : hashes) {
        const auto found = G->mTextureOverrideMap.find(hash);
        if (found == G->mTextureOverrideMap.end()) continue;
        for (TextureOverride& section : found->second) {
            if (section.has_draw_context_match || PartOf(section) != Part::Rehearses) continue;
            ID3D11Resource* chosen = nullptr;
            RunResourceCommandList(&PortApi::g_dev, &PortApi::g_ctx, &section.command_list, &chosen, false);
            RunResourceCommandList(&PortApi::g_dev, &PortApi::g_ctx, &section.post_command_list, &chosen, true);
        }
    }
    before.PutBack();
}

} // namespace MiraPort
