// See bind_calls.h.
#include "../addon_common.h"
#include "bind_calls.h"
#include "cmd_bind_hooks.h"
#include "command_list_registry.h"
#include "../addon/addon.h"
#include "../addon/settings.h"
#include "../core/log.h"
#include "../instrumentation/profiler.h"
#include <mutex>
#include <unordered_map>

namespace BindCalls {
namespace {
// Places in the table of ID3D12GraphicsCommandList, which every later version begins with.
enum Place { kComputeCbv = 37, kGraphicsCbv, kComputeSrv, kGraphicsSrv, kComputeUav, kGraphicsUav, kIndices, kVertices };
constexpr int kBefore = 1; // what the runtime library keeps in front of a table
constexpr int kFunctions = 128; // more than any version has; what follows a table is copied and never used
constexpr GUID kUnwrapped = { 0x7f2c9a11, 0x3b4e, 0x4d6a, { 0x81, 0x2f, 0x5e, 0x9c, 0xd3, 0x7a, 0x1b, 0x42 } };

using RootBuffer = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
using SetIndices = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, const D3D12_INDEX_BUFFER_VIEW*);
using SetVertices = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW*);

const void* const* g_theirs = nullptr; // ReShade's table
const void* g_ours[kBefore + kFunctions]; // never goes: a list may still have it
enum class State : int { Unknown, Taken, Refused };
std::atomic<State> g_state{ State::Unknown };
std::mutex g_mutex; // guards these
std::unordered_map<command_list*, void***> g_lists; // where the pointer to the table is

// ReShade's object is the game's list first and the add-on's one right after.
command_list* ListOf(ID3D12GraphicsCommandList* self)
{
    return reinterpret_cast<command_list*>(reinterpret_cast<void**>(self) + 1);
}
ID3D12GraphicsCommandList* GamesList(command_list* list)
{
    return reinterpret_cast<ID3D12GraphicsCommandList*>(reinterpret_cast<void**>(list) - 1);
}

template <int At> void STDMETHODCALLTYPE OnRootBuffer(ID3D12GraphicsCommandList* self, UINT param, D3D12_GPU_VIRTUAL_ADDRESS va)
{
    reinterpret_cast<RootBuffer>(const_cast<void*>(g_theirs[At]))(self, param, va);
    if (g_addon.disabled || param >= 64) return;
    PROF(PROF_PushDesc);
    CmdBlock* const b = g_command_lists.Block(ListOf(self));
    if (!b) return;
    constexpr bool compute = At == kComputeCbv || At == kComputeSrv || At == kComputeUav;
    CmdRootArgs& args = compute ? b->cmp_root : b->gfx_root;
    (compute ? b->cmp_layout : b->gfx_layout) = args.layout; // the signature it is set on
    args.value[param] = va;
    if constexpr (At == kComputeCbv || At == kGraphicsCbv) {
        args.kind[param] = CmdRootArgs::kCbv;
        if (va) b->cbv.binds[param] = RootCbvBind(va);
    } else {
        args.kind[param] = At == kComputeUav || At == kGraphicsUav ? CmdRootArgs::kUav : CmdRootArgs::kSrv;
    }
}

void STDMETHODCALLTYPE OnIndices(ID3D12GraphicsCommandList* self, const D3D12_INDEX_BUFFER_VIEW* view)
{
    reinterpret_cast<SetIndices>(const_cast<void*>(g_theirs[kIndices]))(self, view);
    if (g_addon.disabled) return;
    PROF(PROF_BindIB);
    IndexBind& ib = g_command_lists.Gfx(ListOf(self)).ib;
    if (!view || !view->BufferLocation) {
        static_cast<BoundBuffer&>(ib) = {};
        return;
    }
    static_cast<BoundBuffer&>(ib) = BoundBuffer(view->BufferLocation);
    ib.index_bytes = view->Format == DXGI_FORMAT_R16_UINT ? 2 : 4;
}

void STDMETHODCALLTYPE OnVertices(ID3D12GraphicsCommandList* self, UINT first, UINT count, const D3D12_VERTEX_BUFFER_VIEW* views)
{
    reinterpret_cast<SetVertices>(const_cast<void*>(g_theirs[kVertices]))(self, first, count, views);
    if (g_addon.disabled || !views || first >= 16) return;
    PROF(PROF_BindVB);
    CmdState& state = g_command_lists.Gfx(ListOf(self));
    for (UINT i = 0, n = (std::min)(count, 16 - first); i < n; ++i) {
        if (!views[i].BufferLocation) continue;
        VertexBind& vb = state.vb[first + i];
        static_cast<BoundBuffer&>(vb) = BoundBuffer(views[i].BufferLocation);
        vb.stride = views[i].StrideInBytes;
    }
}

bool InOneModule(const void* a, const void* b)
{
    HMODULE m[2]{};
    for (int i = 0; i < 2; ++i)
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                static_cast<LPCWSTR>(i ? b : a), &m[i]))
            return false;
    return m[0] == m[1];
}

// Whether this is the game's side of ReShade's list: by where its functions are, and then by what it says itself.
bool Looks(command_list* list)
{
    MEMORY_BASIC_INFORMATION at{};
    const void* const* const own = *reinterpret_cast<const void* const* const*>(list);
    const void* const* const* const place = reinterpret_cast<const void* const* const*>(GamesList(list));
    const void* const* const table = *place;
    if (!VirtualQuery(table, &at, sizeof at) || at.State != MEM_COMMIT || !InOneModule(own, table)) return false;
    const char* const end = static_cast<const char*>(at.BaseAddress) + at.RegionSize;
    if (reinterpret_cast<const char*>(table + kFunctions) > end) return false;
    for (const int f : { 0, 2, (int)kComputeCbv, (int)kVertices })
        if (!InOneModule(table[f], own)) return false;
    ID3D12GraphicsCommandList* native = nullptr;
    return SUCCEEDED(GamesList(list)->QueryInterface(kUnwrapped, reinterpret_cast<void**>(&native))) &&
        native == reinterpret_cast<ID3D12GraphicsCommandList*>(list->get_native());
}

void UseEvents();

void Take(command_list* list)
{
    std::lock_guard l(g_mutex);
    if (g_state == State::Refused) return;
    if (g_state == State::Unknown) {
        if (!Looks(list)) {
            g_state = State::Refused;
            logger::write("Init: ReShade's command list is not the one known here -- buffers are told by its events");
            UseEvents();
            return;
        }
        g_theirs = *reinterpret_cast<const void* const* const*>(GamesList(list));
        memcpy(g_ours, g_theirs - kBefore, sizeof g_ours);
        const auto put = [](Place at, const void* f) { g_ours[kBefore + at] = f; };
        put(kComputeCbv, reinterpret_cast<const void*>(&OnRootBuffer<kComputeCbv>));
        put(kGraphicsCbv, reinterpret_cast<const void*>(&OnRootBuffer<kGraphicsCbv>));
        put(kComputeSrv, reinterpret_cast<const void*>(&OnRootBuffer<kComputeSrv>));
        put(kGraphicsSrv, reinterpret_cast<const void*>(&OnRootBuffer<kGraphicsSrv>));
        put(kComputeUav, reinterpret_cast<const void*>(&OnRootBuffer<kComputeUav>));
        put(kGraphicsUav, reinterpret_cast<const void*>(&OnRootBuffer<kGraphicsUav>));
        put(kIndices, reinterpret_cast<const void*>(&OnIndices));
        put(kVertices, reinterpret_cast<const void*>(&OnVertices));
        g_state = State::Taken;
    }
    auto*** const place = reinterpret_cast<void***>(GamesList(list));
    if (*place != g_theirs) return; // somebody else's by now
    *place = const_cast<void**>(g_ours + kBefore);
    g_lists[list] = place;
}

void OnInit(command_list* list)
{
    if (list->get_device() == g_addon.reshade_device) Take(list);
}
void OnDestroy(command_list* list)
{
    std::lock_guard l(g_mutex);
    g_lists.erase(list);
}

template <auto Fn> struct OfOwnDevice;
template <typename... A, void (*Fn)(command_list*, A...)> struct OfOwnDevice<Fn> {
    static void call(command_list* list, A... a)
    {
        if (list->get_device() == g_addon.reshade_device) Fn(list, a...);
    }
};
void UseEvents()
{
    reshade::register_event<reshade::addon_event::push_descriptors>(&OfOwnDevice<&on_push_descriptors>::call);
    reshade::register_event<reshade::addon_event::bind_vertex_buffers>(&OfOwnDevice<&on_bind_vertex_buffers>::call);
    reshade::register_event<reshade::addon_event::bind_index_buffer>(&OfOwnDevice<&on_bind_index_buffer>::call);
}
} // namespace

void Register()
{
    if (!g_settings.Int(L"bind_calls", 1)) return UseEvents(); // should something else want the list as it is
    reshade::register_event<reshade::addon_event::init_command_list>(&OnInit);
    reshade::register_event<reshade::addon_event::destroy_command_list>(&OnDestroy);
}

void GiveBack()
{
    std::lock_guard l(g_mutex);
    for (const auto& [list, place] : g_lists)
        if (*place == g_ours + kBefore) *place = const_cast<void**>(g_theirs);
    g_lists.clear();
    g_state = State::Refused;
}

bool Taken()
{
    return g_state == State::Taken;
}

} // namespace BindCalls
