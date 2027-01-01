// Resource tracking: the shadow of the game's own bookkeeping, and the resource hooks that write it.
// See resource_tracker.h.
#include "../mods/ib_hash.h"
#include "../addon_common.h"
#include "resource_tracker.h"
#include "command_list_registry.h"
#include "stamp_ledger.h"
#include "../textures/tex_identity.h"
#include "../textures/tex_upload_identity.h"
#include "../textures/tex_hooks.h"
#include "../instrumentation/removal_pin.h" // DEAD-REF: a game buffer we named, destroyed before our list executed
#include "../instrumentation/hot_path.h"
#include "../instrumentation/morph_dump.h"
#include "../instrumentation/profiler.h"
#include "../mods/character_recognition.h" // ForgetAddresses -- what is learned inside a buffer
#include "../mods/component_table.h"
#include "../mods/game_cb_reader.h"
#include "../mods/mod_set.h"
#include "../rt/rt_rings.h" // RtSkinRings::ForgetRange
#include "../textures/mod_texture_store.h" // TexTouchRes
#include "../core/dxgi_bc.h"
#include "../core/frame_clock.h"
#include "../migoto/dx12_bridge.h"
#include "../migoto/port_api.h"
#include <unordered_set>
#include <cstring>
#include "hooks_toggles.h"
#include "../present/present_log.h"
#include "../addon/addon.h"
#include "../present/frame_sync.h"
#include "../shapekeys/shapekey_chain.h"
#include "../textures/tex_toggles.h"
#include "../mods/buffer_relocation.h"
#include "../mira/mira.h"

HooksToggles g_hooks_toggles;
HooksStats g_hooks_stats;

ResourceTracker g_resources;

void ResourceTracker::NoteChange(uint64_t va, uint64_t bytes)
{
    const uint64_t first = va >> kPieceShift;
    const uint64_t pieces = ((va + (std::max)(bytes, uint64_t{ 1 }) - 1) >> kPieceShift) - first + 1;
    for (uint64_t i = 0; i < (std::min)(pieces, (uint64_t)std::size(changes_)); ++i)
        Changes((first + i) << kPieceShift).fetch_add(1, std::memory_order_release);
}

void ResourceTracker::Add(uint64_t va, uint64_t bytes, ID3D12Resource* res)
{
    std::lock_guard lock(mutex_);
    Buffer& at = at_va_[va];
    NoteChange(va, (std::max)(at.bytes, bytes)); // one it takes the place of may have been longer
    at = Buffer{ bytes, res };
    va_of_[reinterpret_cast<uint64_t>(res)] = va;
}

void ResourceTracker::ForgetAt(uint64_t va, uint64_t res)
{
    std::lock_guard lock(mutex_);
    if (const auto i = at_va_.find(va); i != at_va_.end() && i->second.res == reinterpret_cast<ID3D12Resource*>(res)) {
        NoteChange(va, i->second.bytes);
        at_va_.erase(i);
    }
    va_of_.erase(res);
}

bool ResourceTracker::Forget(uint64_t res, uint64_t* va, uint32_t* size)
{
    std::lock_guard lock(mutex_);
    auto it = va_of_.find(res);
    if (it == va_of_.end()) return false;
    if (va) *va = it->second;
    auto vi = at_va_.find(it->second);
    if (size) *size = vi != at_va_.end() ? (uint32_t)vi->second.bytes : 0;
    if (vi != at_va_.end() && vi->second.res == reinterpret_cast<ID3D12Resource*>(res)) {
        NoteChange(vi->first, vi->second.bytes);
        at_va_.erase(vi);
    }
    va_of_.erase(it);
    return true;
}

ID3D12Resource* ResourceTracker::Holding(uint64_t va, uint64_t* offset, uint64_t* bytes) const
{
    struct Seen {
        uint64_t begin = 0;
        Buffer buffer{};
        uint32_t piece = 0; // the 16 MB it was asked for in, whose counter `changes` is
        uint32_t changes = 0;
    };
    constexpr int kSeenBits = 9; // 16 KB, on the threads that record
    thread_local std::unique_ptr<Seen[]> t_seen;
    if (!t_seen) t_seen = std::make_unique<Seen[]>(size_t{ 1 } << kSeenBits);
    // A big buffer by the 64 KB the address is in, whichever mesh in it is bound; a small one, of which drivers lay many
    // into the same 64 KB, by its 256 bytes.
    const auto place = [](uint64_t block) { return block * 0x9E3779B97F4A7C15ull >> (64 - kSeenBits); };
    Seen* const at[2] = { &t_seen[place(va >> 16)], &t_seen[place(va >> 8 | 1ull << 60)] };
    const std::atomic<uint32_t>& changes = Changes(va);
    const uint32_t piece = (uint32_t)(va >> kPieceShift);
    const uint32_t now = changes.load(std::memory_order_acquire);
    for (const Seen* const s : at)
        if (s->changes == now && s->piece == piece && va - s->begin < s->buffer.bytes) {
            *offset = va - s->begin;
            *bytes = s->buffer.bytes;
            return s->buffer.res;
        }
    std::shared_lock lock(mutex_);
    auto i = at_va_.upper_bound(va);
    if (i == at_va_.begin()) return nullptr;
    --i;
    if (va - i->first >= i->second.bytes) return nullptr;
    *at[i->second.bytes < 0x10000] = { i->first, i->second, piece, changes.load(std::memory_order_relaxed) };
    *offset = va - i->first;
    *bytes = i->second.bytes;
    return i->second.res;
}

ID3D12Resource* GameBufferAt(uint64_t va, uint64_t* offset, uint64_t* bytes)
{
    return g_resources.Holding(va, offset, bytes);
}

bool ResourceTracker::Live(uint64_t res) const
{
    std::shared_lock lock(mutex_);
    return va_of_.find(res) != va_of_.end();
}

void ResourceTracker::NoteTexture(uint64_t res)
{
    std::lock_guard lock(textures_mutex_);
    textures_.insert(res);
}

bool ResourceTracker::ForgetTexture(uint64_t res)
{
    std::lock_guard lock(textures_mutex_);
    return textures_.erase(res) != 0;
}

bool ResourceTracker::TextureLive(uint64_t res) const
{
    std::shared_lock lock(textures_mutex_);
    return textures_.contains(res);
}

bool ResourceTracker::ViewedLive(const ResInfo& ri) const
{
    const uint64_t res = reinterpret_cast<uint64_t>(ri.res);
    if (!res) return false;
    if (g_tex_identity.HashOf(res)) return true;
    if (ri.is_buffer ? Live(res) || TextureLive(res) : TextureLive(res) || Live(res)) return true;
    if (g_debug && DiagOnce("VIEW-GONE", (int)(uint32_t)(res >> 4)))
        logger::write("VIEW-GONE f=%u: a descriptor record names %p, a %s the game has freed -- not used", g_frame_id,
            (void*)ri.res, ri.is_buffer ? "buffer" : "texture");
    return false;
}

bool ResourceTracker::VaOf(uint64_t res, uint64_t* va) const
{
    std::shared_lock lock(mutex_);
    auto vi = va_of_.find(res);
    if (vi == va_of_.end()) return false;
    *va = vi->second;
    return true;
}

bool ResourceTracker::InfoOf(uint64_t res, ResInfo* out) const
{
    std::shared_lock lock(mutex_);
    auto vi = va_of_.find(res);
    if (vi == va_of_.end()) return false;
    auto ri = at_va_.find(vi->second);
    if (ri == at_va_.end()) return false;
    *out = InfoOf(ri->first, ri->second);
    return true;
}

bool ResourceTracker::AtVa(uint64_t va, ResInfo* out) const
{
    std::shared_lock lock(mutex_);
    auto si = at_va_.find(va);
    if (si == at_va_.end()) return false;
    *out = InfoOf(si->first, si->second);
    return true;
}

uint32_t ResourceTracker::SizeAtVa(uint64_t va) const
{
    std::shared_lock lock(mutex_);
    auto it = at_va_.find(va);
    return it != at_va_.end() ? (uint32_t)it->second.bytes : 0;
}

size_t ResourceTracker::BufferCount() const
{
    std::shared_lock lock(mutex_);
    return va_of_.size();
}

uint32_t ResourceTracker::StateOf(void* res) const
{
    if (g_mod_textures.IndexOf(reinterpret_cast<ID3D12Resource*>(res)) >= 0)
        return (uint32_t)D3D12_RESOURCE_STATE_COMMON;
    uint32_t state = 0;
    if (state_.find(reinterpret_cast<uint64_t>(res), state)) return state;
    return MigotoPort::kResStateUnknown;
}

void ResourceTracker::NoteState(uint64_t res, uint32_t state)
{
    state_.put(res, state);
}

void ResourceTracker::ForgetState(uint64_t res)
{
    state_.erase(res);
}

static bool IsBackBufferSized(command_list* cmd_list, resource res)
{
    const resource_desc d = cmd_list->get_device()->get_resource_desc(res);
    return d.type == resource_type::texture_2d &&
        d.texture.width == g_frames.bb_width.load(std::memory_order_relaxed) &&
        d.texture.height == g_frames.bb_height.load(std::memory_order_relaxed);
}

void on_barrier(command_list* cmd_list, uint32_t count, const resource* res,
    [[maybe_unused]] const resource_usage* old_s, const resource_usage* new_s)
{
    if (g_addon.disabled) {
        for (uint32_t i = 0; i < count; ++i)
            if (res[i].handle) g_resources.NoteState(res[i].handle, (uint32_t)new_s[i]);
        return;
    }
    PROF(PROF_Barrier);
    HotPath::GpuNoteBarriers(count);
    CmdBlock* const blk = g_command_lists.Block(cmd_list);
    for (uint32_t i = 0; i < count; ++i)
        if (res[i].handle) {
            if (blk && new_s[i] == resource_usage::general &&
                g_frames.frame_end_armed.load(std::memory_order_relaxed) && IsBackBufferSized(cmd_list, res[i]))
                blk->frame_end_gen = blk->gen;
#ifdef WWMI_DEBUG
            if (blk && (new_s[i] == resource_usage::general || old_s[i] == resource_usage::general) &&
                g_present_log.left.load(std::memory_order_relaxed) > 0 && IsBackBufferSized(cmd_list, res[i])) {
                if (blk->bb_notes_gen != blk->gen) {
                    blk->bb_notes.clear();
                    blk->bb_notes_gen = blk->gen;
                }
                blk->bb_notes.push_back({ res[i].handle, (uint32_t)old_s[i], (uint32_t)new_s[i] });
            }
#endif
            g_resources.NoteState(res[i].handle, (uint32_t)new_s[i]);
            if (blk && ((uint32_t)new_s[i] & (uint32_t)resource_usage::unordered_access)) {
                auto& v = blk->uav_recent;
                size_t old = 0;
                while (old < v.size() && v[old].frame + 1 < g_frame_id) ++old;
                if (old) v.erase(v.begin(), v.begin() + old);
                v.push_back(UavNote{ res[i].handle, g_frame_id });
            }
        }
}

bool on_create_resource(device*, resource_desc& desc, subresource_data*, resource_usage)
{
    if (g_addon.is_dx12 && g_addon.RecordsContent() && desc.type == resource_type::buffer &&
        (desc.usage & resource_usage::unordered_access) != resource_usage::unordered_access) {
        const uint64_t sz = desc.buffer.size;
        if (sz && sz <= 0xFFFFFFFFull) {
            const unsigned h = PortApi::GameComputeUavBufferHash((unsigned)sz);
            if (h && PortApi::ShapeKeyCallbackDeclaresHash(h)) {
                desc.usage |= resource_usage::unordered_access;
                if (ProbeArmed() && DiagOnce("UAVFLAG", (int)h))
                    logger::write("UAVFLAG: buffer %llu B (desc %08x) created WITHOUT "
                                  "ALLOW_UNORDERED_ACCESS -- added it, so WWMI's atomic_iadd into u0 has "
                                  "a valid view. Size and placement unchanged.",
                        (unsigned long long)sz, h);
                return true; // desc modified
            }
        }
    }

    return false;
}

void on_init_resource(
    device*, const resource_desc& desc, const subresource_data* init_data, resource_usage, resource res)
{
    g_hooks_stats.init_res_all.fetch_add(1, std::memory_order_relaxed);
    if (desc.type != resource_type::buffer && res.handle) g_resources.NoteTexture(res.handle);
    if (desc.type == resource_type::buffer) {
        ID3D12Resource* d3d12_res = reinterpret_cast<ID3D12Resource*>(res.handle);
        if (d3d12_res) {
            uint64_t va = d3d12_res->GetGPUVirtualAddress();
            if (va != 0) {
                g_hooks_stats.init_res_buf.fetch_add(1, std::memory_order_relaxed);
                g_resources.Add(va, desc.buffer.size, d3d12_res);
            }
        }
    } else if (desc.type == resource_type::texture_2d) {
        ModSetScope set_scope(nullptr);
        g_tex_identity.Insert(res.handle,
            { desc.texture.width, desc.texture.height, (uint32_t)desc.texture.format,
                desc.texture.levels ? desc.texture.levels : 1u,
                desc.texture.depth_or_layers ? desc.texture.depth_or_layers : 1u, // mips/arr for RfxTexClass
                (uint32_t)(desc.usage &
                    (resource_usage::render_target | resource_usage::depth_stencil |
                        resource_usage::unordered_access)) == 0 &&
                    (uint64_t)desc.texture.width * desc.texture.height >= kTexHashFloorPx });
        if (g_debug) {
            uint32_t tf = (uint32_t)desc.texture.format;
            uint32_t tw = desc.texture.width;
            uint32_t th = desc.texture.height;
            if (DxgiIsBc(tf) && (uint64_t)tw * th >= 256ull * 256ull) {
                static ProbeBudget sn;
                if (sn.take(601))
                    logger::trace("STREAMNEW res=%llx %ux%u mips=%u fmt=%u initData=%d", (unsigned long long)res.handle,
                        tw, th, desc.texture.levels, tf, (int)(init_data != nullptr));
            }
        }
        if (init_data && init_data[0].data && res.handle && g_addon.RecordsContent())
            g_tex_upload.HashFromUpload(reinterpret_cast<ID3D12Resource*>(res.handle),
                (const uint8_t*)init_data[0].data, init_data[0].row_pitch);
    }
}

void ForgetMeshesAt(uint64_t va, uint64_t bytes, const char* why)
{
    g_recognition.ForgetAddresses(va, bytes, why);
    IbHash::ForgetRange(va, bytes);
    MiraDx12::ForgetMeshes(va, bytes);
}

bool on_copy_buffer_region(command_list*, resource, uint64_t, resource dest, uint64_t dest_offset, uint64_t size)
{
    PROF(PROF_CopyBufRegion);
    if (!dest.handle || !size) return false;
    if (const uint64_t va = reinterpret_cast<ID3D12Resource*>(dest.handle)->GetGPUVirtualAddress())
        ForgetMeshesAt(va + dest_offset, size, "the game copied other data there");
    return false;
}

void on_destroy_resource(device*, resource res)
{
    RemovalPin::OnDestroyResource(reinterpret_cast<const void*>(res.handle), "the game");
    uint64_t gone_va = 0;
    uint32_t gone_bytes = 0;
    // Recorded BEFORE it is forgotten: this is the only moment the handle is known to have been ours.
    const bool buffer = g_resources.Forget(res.handle, &gone_va, &gone_bytes);
    if (buffer) {
        MorphDump::NoteResourceErased(res.handle);
        ForgetMeshesAt(gone_va, gone_bytes, "the buffer is destroyed");
        g_rt_rings.ForgetRange(gone_va, gone_bytes); // and the RT skin rings inside it
        if (gone_va && gone_bytes) g_recognition.ForgetSkinOutRange(gone_va, gone_bytes); // and the skin-cache outputs
    }
    const bool texture = !buffer && g_resources.ForgetTexture(res.handle);
    if (!buffer) {
        TexOnDestroyed(res.handle);
        g_stamps.ForgetResource(res.handle); // re-stamp must not target a reused ptr's old slot
    }
    g_resources.ForgetState(res.handle);
    if (texture) return;
    if (g_hooks_toggles.reloc_forget_on_destroy) g_buffer_reloc.ForgetResource((uint64_t)res.handle);
    SkOnDestroyed(reinterpret_cast<ID3D12Resource*>(res.handle));
    g_game_cbs.Forget(reinterpret_cast<ID3D12Resource*>(res.handle));
    MiraDx12::ForgetResource(reinterpret_cast<ID3D12Resource*>(res.handle));
}
