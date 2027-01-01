// port_api: their override sections and command lists, run for a draw the addon hands in.
#include "port_api_internal.h"
#include "globals.h"
#include "IniHandler.h"
#include "CommandList.h"
#include "ResourceHash.h"
#include "DrawCallInfo.h"
#include "HackerDevice.h"
#include "HackerContext.h"
#include "frame_analysis_engine.h"
#include "profiling.h"
#include "command_observer.h"
#include "Mira/KnownCast.h"
#include "selection_watch.h"
#include "port_toggles.h" // g_port_post_split
#include "dx12_context.h"
#include "dx12_context_impl.h"
#include "dx12_pipeline.h"
#include "dx12_wrap.h"
#include "../core/log.h"
#include "../mira/engine/match_port.h"
#include "../mira/engine/pack_port.h"
#include "prof_core.h" // PROF(PL_*): the engine-lock WAITs measured apart from the work, the lookups
#include "../core/fold_case.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <typeinfo>
#include <unordered_map>
#include <vector>

namespace PortApi {

namespace {

DrawCallInfo ToCallInfo(const DrawInfo* d)
{
    DrawCallInfo ci;
    if (!d) return ci;
    if (d->dispatch) {
        ci.type = DrawCall::Dispatch;
        ci.ThreadGroupCountX = d->thread_group_x;
        ci.ThreadGroupCountY = d->thread_group_y;
        ci.ThreadGroupCountZ = d->thread_group_z;
        return ci;
    }
    // DX12 uses the instanced API for both. Preserve the DX11 plain type for a single instance at zero.
    const bool instanced = d->instance_count != 1 || d->first_instance != 0;
    if (d->indexed)
        ci.type = instanced ? DrawCall::DrawIndexedInstanced : DrawCall::DrawIndexed;
    else
        ci.type = instanced ? DrawCall::DrawInstanced : DrawCall::Draw;
    ci.VertexCount = d->vertex_count;
    ci.IndexCount = d->index_count;
    ci.InstanceCount = d->instance_count;
    ci.FirstVertex = d->first_vertex;
    ci.FirstIndex = d->first_index;
    ci.FirstInstance = d->first_instance;
    return ci;
}

struct ListRuns {
    std::wstring name;
    bool post = false;
    unsigned runs = 0;
    uint64_t ns = 0;
};
std::mutex g_list_runs_mtx;
std::unordered_map<uintptr_t, ListRuns> g_list_runs;
std::atomic<bool> g_list_runs_on{ false };

class ListRunTimer {
public:
    ListRunTimer(CommandList* list, bool post)
        : list_(list)
        , post_(post)
        , t0_(g_list_runs_on.load(std::memory_order_relaxed) && list ? prof_qpc_now() : -1)
    {}
    ~ListRunTimer()
    {
        if (t0_ < 0) return;
        const uint64_t ns = (uint64_t)((prof_qpc_now() - t0_) * 1000000000.0 / (double)prof_qpc_freq());
        std::lock_guard<std::mutex> l(g_list_runs_mtx);
        ListRuns& r = g_list_runs[(uintptr_t)list_ | (post_ ? 1 : 0)];
        if (r.name.empty()) {
            r.name = list_->ini_section.empty() ? L"(unnamed)" : list_->ini_section.str();
            r.post = post_;
        }
        ++r.runs;
        r.ns += ns;
    }

private:
    CommandList* list_;
    bool post_;
    int64_t t0_;
};

// What the lists of one draw read and hold back of its slots goes from one to the next of them, as it does in their own
// draw hooks. Whoever runs lists so ends the scope after the last one, before anything else looks at the slots.
enum class SlotScope { End, Keep };
void RunList(CommandList* list, DrawCallInfo* ci, bool post, SlotScope scope = SlotScope::End)
{
    ListRunTimer timer(list, post);
    RunCommandListInScope(&g_dev, &g_ctx, list, ci, post);
    if (scope == SlotScope::End) EndSlotCacheScope(&g_ctx);
}

bool RunExplicitHook(CommandListCommand* inner, CommandListState* state)
{
    if (!g_list_runs_on.load(std::memory_order_relaxed)) return false;
    auto* rc = static_cast<RunExplicitCommandList*>(inner);
    if (MigotoPort::g_present_redraw || !rc->command_list_section || rc->run_pre_and_post_together ||
        state->recursion > MAX_COMMAND_LIST_RECURSION)
        return false;
    CommandList* list =
        state->post ? &rc->command_list_section->post_command_list : &rc->command_list_section->command_list;
    ListRunTimer timer(list, state->post);
    inner->run(state);
    return true;
}

const bool s_run_hook_set = (MigotoPort::CommandObserverInstance().SetRunExplicitHook(&RunExplicitHook), true);

} // namespace

// ---- PRE/POST SPLIT -------------------------------------------------------------------------------
//
// Their Before* stashes the matched section's post list and After* runs it -- ACROSS the draw
// (HackerContext.cpp BeforeDispatch/AfterDispatch, BeforeDraw/AfterDraw).
//
// It is not cosmetic. RabbitFX's [CommandListSetTextures] saves the game's texture
// (`ResourceTempT7 = ref ps-t7`), binds the mod's (`ps-t7 = ref ResourceDiffuse`), and ends with
// `post run = CommandListResetTextures`, which puts the GAME's texture back. Running that post list
// before the draw means the mod texture is bound and restored again with no draw in between -- the draw
// samples VANILLA.
//
// A queue rather than a single slot: several sections can match one draw (TextureOverride matches are
// sorted by match_priority and ALL of them run), so every matched post list has to be held and then run
// in the same order theirs would.
namespace {

struct PendingPost {
    CommandList* list;
    DrawCallInfo ci; // by value: theirs passes the same call_info to both phases, and the caller's
    // DrawCallInfo is a stack local that is gone by the time After* runs.
};
thread_local std::vector<PendingPost> t_pending_post;
thread_local std::vector<PendingPost> t_late_post;
thread_local bool t_post_late = false;

void QueuePost(CommandList* list, const DrawCallInfo& ci)
{
    if (!list) return;
    if (!MigotoPort::g_port_post_split) {
        DrawCallInfo tmp = ci;
        RunList(list, &tmp, true);
        return;
    }
    std::vector<PendingPost>& queue = t_post_late ? t_late_post : t_pending_post;
    if (queue.size() == 64) {
        static bool once = false;
        if (!once) {
            once = true;
            logger::write("PENDING-POST LEAK: %zu queued post lists with no drain -- a QueuePost site is "
                          "missing its RunPendingPost()",
                queue.size());
        }
    }
    queue.push_back({ list, ci });
    t_posts_queued = true;
}

} // namespace

LateStagePost::LateStagePost()
    : was_(t_post_late)
{
    t_post_late = true;
}

LateStagePost::~LateStagePost()
{
    t_post_late = was_;
}

void RunQueuedPosts()
{
    t_posts_queued = false;
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    static thread_local std::vector<PendingPost> t_spare; // its memory goes round; empty inside a list that gets here again
    std::vector<PendingPost> run = std::move(t_spare);
    run.swap(t_pending_post);
    run.insert(run.end(), t_late_post.begin(), t_late_post.end());
    t_late_post.clear();
    for (PendingPost& p : run) RunList(p.list, &p.ci, true, SlotScope::Keep);
    EndSlotCacheScope(&g_ctx);
    run.clear();
    t_spare = std::move(run);
}

void RunResolvedCommandList(const void* explicit_section, DrawInfo* draw)
{
    std::unique_lock<EngineMutex> engine_lk(EngineLock(), std::defer_lock);
    {
        PROF(PL_SK_Lock);
        engine_lk.lock();
    }
    if (!g_loaded || !explicit_section) return;
    ExplicitCommandListSection* s = (ExplicitCommandListSection*)explicit_section;
    DrawCallInfo ci = ToCallInfo(draw);
    RunList(&s->command_list, &ci, false);
    QueuePost(&s->post_command_list, ci);
    if (draw && ci.skip) draw->skip = true;
}

bool DispatchShaderOverride(uint64_t shader_hash, DrawInfo* draw)
{
    if (!OverrideHashKnown(shader_hash)) return false;
    std::unique_lock<EngineMutex> engine_lk(EngineLock(), std::defer_lock);
    {
        PROF(PL_Disp_Lock);
        engine_lk.lock();
    } // the wait, measured apart from the work (see SK:Lock)
    if (!g_loaded) return false;
    if (!G->fix_enabled) return false;
    ShaderOverrideMap::iterator it = lookup_shaderoverride(shader_hash);
    if (it == G->mShaderOverrideMap.end()) return false;

    DrawCallInfo ci = ToCallInfo(draw);

    bool use_orig = false;
    ShaderOverride& so = it->second;
    if (so.depth_filter != DepthBufferFilter::NONE && draw && draw->depth_known) {
        if (so.depth_filter == DepthBufferFilter::DEPTH_ACTIVE && !draw->depth_active)
            use_orig = true;
        else if (so.depth_filter == DepthBufferFilter::DEPTH_INACTIVE && draw->depth_active)
            use_orig = true;
    }
    if (use_orig) {
        static bool once = false;
        if (!once) {
            once = true;
            logger::write("SHADEROVR: the legacy depth_filter asked for the ORIGINAL shader; replacement is "
                          "the DXIL wall, so only the decision is portable. The command list still runs -- "
                          "theirs runs it before the use_orig branch as well (HackerContext.cpp "
                          "ProcessShaderOverride).");
        }
    }

    RunList(&it->second.command_list, &ci, false);
    QueuePost(&it->second.post_command_list, ci); // runs in RunPendingPost, after the dispatch
    if (draw && ci.skip) draw->skip = true;
    return true;
}

namespace {

void FindTextureOverridesByHash(uint32_t hash, TextureOverrideMatches* matches, DrawCallInfo* call_info)
{
    TextureOverrideMap::iterator i = lookup_textureoverride(hash);
    if (i == G->mTextureOverrideMap.end()) return;
    if (call_info) MiraPort::SeenAs(hash);
    const TextureOverrideList::DrawTest* const tests = call_info ? i->second.DrawTests() : nullptr;
    for (size_t n = 0; n < i->second.size(); ++n) {
        if (tests && tests[n].Rejects(*call_info)) continue;
        TextureOverride& to = i->second[n];
        if (MiraPort::Refused(to)) continue;
        if (!to.has_draw_context_match) {
            if (call_info) to.tally.hit(G->frame_no);
            matches->push_back(&to);
            continue;
        }
        if (!call_info) continue; // section wants draw context and we have none: no match, not a crash
        if (!to.match_first_vertex.matches_uint(call_info->FirstVertex)) continue;
        if (!to.match_first_index.matches_uint(call_info->FirstIndex)) continue;
        if (!to.match_first_instance.matches_uint(call_info->FirstInstance)) continue;
        if (!to.match_vertex_count.matches_uint(call_info->VertexCount)) continue;
        if (!to.match_index_count.matches_uint(call_info->IndexCount)) continue;
        if (!to.match_instance_count.matches_uint(call_info->InstanceCount)) continue;
        to.tally.hit(G->frame_no);
        matches->push_back(&to);
    }
}

} // namespace

bool ShaderOverrideMatches(uint64_t shader_hash)
{
    return OverrideHashKnown(shader_hash);
}

// ---- currently-bound shader state -------------------------------------------------------------
// Their CommandList.cpp process_shader_filter() -- the bare `cs`/`vs`/`ps` operand behind every
// `if cs == 3381.4444` -- resolves in three steps:
//     mHackerContext->mCurrent<Stage>ShaderHandle   ->  FindShaderRecord()  ->  filter_index
// It only ever READS those; SetBoundShader below is what fills them in. With no handle,
// `if (!shader) return -0.0;` takes, silently, because -0.0 is a legitimate value, not an error.
//
// `ini_hash` is the hash to publish into THEIR map -- i.e. the space their [ShaderOverride] sections
// are keyed in. The caller decides: unmapped DX12 hashes publish as themselves and simply find no
// override (process_shader_filter then returns positive 0.0, "bound but no ShaderOverride", which is
// the honest answer), while a shader we have positively identified can publish the DX11 hash the ini
// keys on. We do not guess that here -- a wrong identification would make a `handling = skip` section
// cancel a real game dispatch.
//
// The handle is opaque: their code uses it only as a map key and as a non-null test, never dereferencing it. We hand out
// one stable record per hash rather than casting the hash to a pointer, so the value is a real address we own, and
// what their maps say about the shader is found there.
namespace {
// Engine lock held. Element addresses survive rehash and the hash table lives for the engine lifetime.
HackerContext::ShaderRecord& ShaderRecordOf(uint64_t hash)
{
    static auto* const records = new std::unordered_map<uint64_t, HackerContext::ShaderRecord>;
    auto [it, added] = records->try_emplace(hash);
    if (added) {
        it->second.hash = hash;
        G->mShaders[reinterpret_cast<ID3D11DeviceChild*>(&it->second)] = hash;
    }
    return it->second;
}
ID3D11DeviceChild* ShaderToken(uint64_t hash)
{
    return hash ? reinterpret_cast<ID3D11DeviceChild*>(&ShaderRecordOf(hash)) : nullptr;
}
}

void RegisterShaderHash(uint64_t ini_hash)
{
    std::lock_guard<EngineMutex> lk(EngineLock());
    if (g_loaded) ShaderToken(ini_hash);
}

void SetBoundShader(char stage, uint64_t ini_hash)
{
    if (!g_loaded) return;
    ID3D11DeviceChild* handle = ShaderToken(ini_hash);

    switch (stage) {
    case 'v':
        g_ctx.mCurrentVertexShaderHandle = (ID3D11VertexShader*)handle;
        g_ctx.mCurrentVertexShader = ini_hash;
        break;
    case 'h':
        g_ctx.mCurrentHullShaderHandle = (ID3D11HullShader*)handle;
        g_ctx.mCurrentHullShader = ini_hash;
        break;
    case 'd':
        g_ctx.mCurrentDomainShaderHandle = (ID3D11DomainShader*)handle;
        g_ctx.mCurrentDomainShader = ini_hash;
        break;
    case 'g':
        g_ctx.mCurrentGeometryShaderHandle = (ID3D11GeometryShader*)handle;
        g_ctx.mCurrentGeometryShader = ini_hash;
        break;
    case 'p':
        g_ctx.mCurrentPixelShaderHandle = (ID3D11PixelShader*)handle;
        g_ctx.mCurrentPixelShader = ini_hash;
        break;
    case 'c':
        g_ctx.mCurrentComputeShaderHandle = (ID3D11ComputeShader*)handle;
        g_ctx.mCurrentComputeShader = ini_hash;
        break;
    default: break;
    }
}

float BoundShaderFilter(char stage, uint64_t* out_hash, int* out_have_handle, int* out_in_mshaders)
{
    if (out_hash) *out_hash = 0;
    if (out_have_handle) *out_have_handle = 0;
    if (out_in_mshaders) *out_in_mshaders = 0;
    if (!g_loaded) return -0.0f;

    // Same switch as theirs, same "negative zero means no shader bound" convention.
    ID3D11DeviceChild* handle = nullptr;
    uint64_t h = 0;
    switch (stage) {
    case 'v':
        handle = g_ctx.mCurrentVertexShaderHandle;
        h = g_ctx.mCurrentVertexShader;
        break;
    case 'h':
        handle = g_ctx.mCurrentHullShaderHandle;
        h = g_ctx.mCurrentHullShader;
        break;
    case 'd':
        handle = g_ctx.mCurrentDomainShaderHandle;
        h = g_ctx.mCurrentDomainShader;
        break;
    case 'g':
        handle = g_ctx.mCurrentGeometryShaderHandle;
        h = g_ctx.mCurrentGeometryShader;
        break;
    case 'p':
        handle = g_ctx.mCurrentPixelShaderHandle;
        h = g_ctx.mCurrentPixelShader;
        break;
    case 'c':
        handle = g_ctx.mCurrentComputeShaderHandle;
        h = g_ctx.mCurrentComputeShader;
        break;
    default: return -0.0f;
    }
    if (out_hash) *out_hash = h;
    if (!handle) return -0.0f;
    if (out_have_handle) *out_have_handle = 1;

    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    if (out_in_mshaders) *out_in_mshaders = 1;
    const ShaderOverride* const ov = g_ctx.FindShaderRecord(handle)->shader_override;
    if (!ov) return 0.0f;
    if (ov->filter_index != FLT_MAX) return ov->filter_index;
    return 1.0f; // matched, but the section declares no filter_index
}

void SetPixelShaderTextures(uint64_t ini_hash, uint64_t lo, uint64_t hi, bool known)
{
    if (!ini_hash) return;
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    if (!g_loaded) return;
    HackerContext::ShaderRecord& record = ShaderRecordOf(ini_hash);
    if (!known) {
        lo = (1ull << 9) - 1;
        hi = 0;
    }
    if (record.declared && !(lo & ~record.textures[0]) && !(hi & ~record.textures[1])) return;
    const auto [i, added] = G->mShaderBindingsCache.try_emplace(ini_hash);
    if (added) ShaderMapsChanged();
    ShaderBindings& b = i->second;
    const uint64_t halves[2] = { lo, hi };
    for (uint32_t k = 0; k < 2; ++k) {
        for (uint64_t left = halves[k]; left; left &= left - 1) {
            unsigned long bit = 0;
            _BitScanForward64(&bit, left);
            ShaderResource& slot = b.resources.declare(k * 64 + bit);
            if (slot.type != ShaderResourceType::NONE) continue;
            slot.type = ShaderResourceType::TYPED;
            slot.dimension = D3D_SRV_DIMENSION_TEXTURE2D;
            b.resource_slots.include(k * 64 + bit);
        }
        record.textures[k] |= halves[k];
    }
    record.declared = true;
}

void ShaderOverrideSection(uint64_t shader_hash, wchar_t* out, size_t out_chars)
{
    if (!out || !out_chars) return;
    out[0] = 0;
    if (!g_loaded) return;
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    ShaderOverrideMap::iterator it = lookup_shaderoverride(shader_hash);
    if (it == G->mShaderOverrideMap.end()) return;
    wcsncpy_s(out, out_chars, it->second.first_ini_section.c_str(), _TRUNCATE);
}

namespace {
struct SectionHit {
    TextureOverride* to = nullptr;
    ExplicitCommandListSection* ex = nullptr;
};

bool SameName(const std::wstring& a, const wchar_t* b, size_t nb)
{
    if (a.size() != nb) return false;
    for (size_t i = nb; i-- > 0;)
        if (a[i] != b[i]) return false;
    return true;
}

SectionHit FindSection(const wchar_t* fq)
{
    struct Memo {
        unsigned gen = ~0u;
        std::wstring key;
        SectionHit hit;
    };
    thread_local Memo t_memo[16];
    thread_local unsigned t_next = 0;
    const unsigned gen = LoadGeneration();
    const size_t n = wcslen(fq);
    for (const Memo& m : t_memo)
        if (m.gen == gen && SameName(m.key, fq, n)) return m.hit;
    SectionHit h;
    const std::wstring w(fq, n);
    auto& idx = SectionIndex();
    auto it = idx.find(w);
    if (it != idx.end()) {
        h.to = it->second;
    } else {
        auto& xidx = ExplicitIndex();
        auto xit = xidx.find(w);
        if (xit != xidx.end()) h.ex = xit->second;
    }
    Memo& m = t_memo[t_next++ & 15];
    m.gen = gen;
    m.key = w;
    m.hit = h;
    return h;
}
} // namespace

namespace {
// `find` names the section, once it is known that it is to run. Engine lock held.
template <class Find> bool RunSection(Find&& find, DrawInfo* draw, SlotScope scope)
{
    if (draw)
        draw->srv_gen_at_entry = MigotoPort::SrvWriteGen(); // under the lock: nothing of another section's can follow
    if (!g_loaded) return false;
    if (!G->fix_enabled) return false; // the Mods are hidden
    g_ctx.RestoreInputLayout();
    g_ctx.mDrawPipeline = draw ? draw->pso : 0;
    ProfScope lookup_scope(PL_DI_PsLookup); // name -> section, ended before the list runs
    DrawCallInfo ci = ToCallInfo(draw);
    const SectionHit hit = find();
    lookup_scope.End();
    if (hit.to) {
        if (MiraPort::Refused(*hit.to) || MiraPort::PartOf(*hit.to) == MiraPort::Part::Off) return false;
        if (draw) hit.to->tally.hit(G->frame_no);
        RunList(&hit.to->command_list, &ci, false, scope);
        QueuePost(&hit.to->post_command_list, ci); // runs in RunPendingPost, after the draw
        if (draw && ci.skip) draw->skip = true;
        return true;
    }
    if (hit.ex) {
        RunList(&hit.ex->command_list, &ci, false, scope);
        QueuePost(&hit.ex->post_command_list, ci); // runs in RunPendingPost, after the draw
        if (draw && ci.skip) draw->skip = true;
        return true;
    }
    return false;
}
} // namespace

bool RunSectionByName(const wchar_t* fq_section, DrawInfo* draw)
{
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    return RunSection([&] { return fq_section ? FindSection(fq_section) : SectionHit{}; }, draw, SlotScope::End);
}

bool RunSectionThenPost(const wchar_t* fq_section, DrawInfo* draw)
{
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    const bool ran = RunSectionByName(fq_section, draw);
    RunPendingPost();
    return ran;
}

bool RunSectionThenPost(NamedSection& section, DrawInfo* draw)
{
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    const bool ran = RunSection(
        [&]() -> SectionHit {
            if (section.generation != LoadGeneration()) {
                const SectionHit hit = FindSection(section.name.c_str());
                section.texture_override = hit.to;
                section.command_list = hit.ex;
                section.generation = LoadGeneration();
            }
            return { static_cast<TextureOverride*>(section.texture_override),
                static_cast<ExplicitCommandListSection*>(section.command_list) };
        },
        draw, SlotScope::Keep);
    RunPendingPost();
    EndSlotCacheScope(&g_ctx);
    return ran;
}

namespace {
thread_local void (*g_cmd_cb)(const wchar_t*, void*) = nullptr;
thread_local void* g_cmd_cb_user = nullptr;

void CommandTrampoline(const wchar_t* ini_line, void*)
{
    if (!g_cmd_cb || !ini_line) return;
    PROF(PL_PS_Trace);
    g_cmd_cb(ini_line, g_cmd_cb_user);
}
} // namespace

void SetCommandObserver(void (*fn)(const wchar_t* ini_line, void* user), void* user)
{
    g_cmd_cb = fn;
    g_cmd_cb_user = user;
    MigotoPort::g_command_observer.SetObserver(fn ? &CommandTrampoline : nullptr, nullptr);
}

namespace {
thread_local bool (*g_typed_cb)(const ObservedCommand&, void*) = nullptr;
thread_local void* g_typed_cb_user = nullptr;

const wchar_t* NameIn(std::unordered_map<const void*, const std::wstring*>& idx, const void* p)
{
    if (!p) return nullptr;
    auto it = idx.find(p);
    return (it == idx.end() || it->second->empty()) ? nullptr : it->second->c_str();
}

bool TypedTrampoline(const MigotoPort::ObservedCmd& in, void*)
{
    // What a Mod that is only about to come on hands over, to RabbitFX for one, is not for the draws that follow.
    if (!g_typed_cb || Mira::Packs::rehearsing) return true;
    PROF(PL_PS_Observe);
    ObservedCommand o;
    if (in.kind == MigotoPort::ObservedCmd::Kind::RunList)
        o.kind = ObservedCommand::Kind::RunList;
    else if (in.kind == MigotoPort::ObservedCmd::Kind::ResourceCopy)
        o.kind = ObservedCommand::Kind::ResourceCopy;
    else
        return true;

    o.run_explicit = in.run_explicit; // their resolved section, for RunResolvedCommandList
    // THEIR enum, evaluated HERE, so the addon never carries a copy of the constants that could drift.
    o.dst_is_custom = ((ResourceCopyTargetType)in.dst_type == ResourceCopyTargetType::CUSTOM_RESOURCE);
    o.dst_is_srv = ((ResourceCopyTargetType)in.dst_type == ResourceCopyTargetType::SHADER_RESOURCE);
    o.dst_is_vb = ((ResourceCopyTargetType)in.dst_type == ResourceCopyTargetType::VERTEX_BUFFER);
    o.dst_is_ib = ((ResourceCopyTargetType)in.dst_type == ResourceCopyTargetType::INDEX_BUFFER);
    o.dst_is_this = ((ResourceCopyTargetType)in.dst_type == ResourceCopyTargetType::THIS_RESOURCE);
    o.src_is_custom = ((ResourceCopyTargetType)in.src_type == ResourceCopyTargetType::CUSTOM_RESOURCE);
    o.dst_shader = (char)in.dst_shader;
    o.dst_slot = in.dst_slot;
    o.post = in.post;
    if (o.kind == ObservedCommand::Kind::RunList) {
        o.run_target = NameIn(ExplicitNameIndex(), in.run_explicit);
        if (!o.run_target && in.run_target && *in.run_target) o.run_target = in.run_target;
    } else {
        if (o.dst_is_custom) o.dst_resource = NameIn(CustomResourceNameIndex(), in.dst_custom);
        o.src_custom = in.src_custom;
    }
    return g_typed_cb(o, g_typed_cb_user);
}
} // namespace

void SendHeldBinds()
{
    FlushSlotCache(&g_ctx);
}

void SetTypedObserver(bool (*fn)(const ObservedCommand&, void* user), void* user, bool learns)
{
    g_typed_cb = fn;
    g_typed_cb_user = user;
    MigotoPort::g_command_observer.SetTypedObserver(fn ? &TypedTrampoline : nullptr, nullptr, learns);
}

void TypedObserverWaits(bool on)
{
    MigotoPort::g_command_observer.TypedObserverWaits(on);
}

const wchar_t* CustomResourceName(const void* custom)
{
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    return NameIn(CustomResourceNameIndex(), custom);
}

void SetDrawCallback(void (*fn)(const ModDraw&, void* user), void* user)
{
    MigotoPort::SetModDrawCallback(fn, user);
}

int DispatchTextureOverride(uint32_t texture_hash, DrawInfo* draw)
{
    if (!TextureOverrideHashKnown(texture_hash)) return 0; // no section for this hash: nothing to run, no lock
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    if (!g_loaded) return 0;
    if (!G->fix_enabled) return 0; // the Mods are hidden

    DrawCallInfo ci = ToCallInfo(draw);

    TextureOverrideMatches matches;
    FindTextureOverridesByHash(texture_hash, &matches, &ci);

    for (TextureOverride* to : matches) {
        RunList(&to->command_list, &ci, false);
        QueuePost(&to->post_command_list, ci); // runs in RunPendingPost, after the draw
    }
    if (draw && ci.skip) draw->skip = true;
    return (int)matches.size();
}

namespace {

bool ListAssignsThis(const CommandList* cl, std::vector<const void*>& seen)
{
    if (!cl) return false;
    for (const auto& cmd : cl->commands) {
        CommandListCommand* c = MigotoPort::g_command_observer.Unwrap(cmd.get());
        if (auto* rc = known_cast<ResourceCopyOperation*>(c))
            if (rc->dst.type == ResourceCopyTargetType::THIS_RESOURCE) return true;
        if (auto* ic = known_cast<IfCommand*>(c)) {
            if (ListAssignsThis(ic->true_commands_pre.get(), seen) ||
                ListAssignsThis(ic->true_commands_post.get(), seen) ||
                ListAssignsThis(ic->false_commands_pre.get(), seen) ||
                ListAssignsThis(ic->false_commands_post.get(), seen))
                return true;
        }
        if (auto* rc = known_cast<RunExplicitCommandList*>(c)) {
            ExplicitCommandListSection* s = rc->command_list_section;
            if (!s) continue;
            if (std::find(seen.begin(), seen.end(), (const void*)s) != seen.end()) continue;
            seen.push_back(s);
            if (ListAssignsThis(&s->command_list, seen) || ListAssignsThis(&s->post_command_list, seen)) return true;
        }
    }
    return false;
}

void LogSelClass(TextureOverride* to, bool sel)
{
    static std::vector<const TextureOverride*> s_logged;
    static bool s_was_armed = false;
    if (!G->analyse_frame) {
        s_was_armed = false;
        return;
    }
    if (!s_was_armed) {
        s_logged.clear();
        s_was_armed = true;
    }
    if (std::find(s_logged.begin(), s_logged.end(), to) != s_logged.end()) return;
    s_logged.push_back(to);
    {
        std::string cmds;
        const auto commands = [](const auto& list) { return std::to_string(list ? list->commands.size() : 0); };
        for (const auto& cmd : to->command_list.commands) {
            CommandListCommand* c = MigotoPort::g_command_observer.Unwrap(cmd.get());
            cmds += " ";
            cmds += typeid(*c).name();
            if (auto* ic = known_cast<IfCommand*>(c))
                cmds += "{" + commands(ic->true_commands_pre) + "/" + commands(ic->false_commands_pre) + "}";
            if (auto* rc = known_cast<ResourceCopyOperation*>(c))
                cmds += "(dst=" + std::to_string((unsigned)rc->dst.type) + ")";
        }
        logger::write("SELCLASS %ls: assigns this=%d | pre:%s | post=%zu", to->ini_section.c_str(), (int)sel,
            cmds.c_str(), to->post_command_list.commands.size());
    }
}

// What is found out about the lists of sections holds until the next load, and until a Mod is switched: while one is
// about to come on, its lists are not its own (Mira/PackSwitch.h).
uint64_t ListsGeneration()
{
    return (uint64_t)LoadGeneration() << 32 | MiraPort::PacksRevision();
}

bool SelectsResource(TextureOverride* to)
{
    static std::unordered_map<const TextureOverride*, bool> s_cache;
    static uint64_t s_gen = ~0ull;
    const uint64_t gen = ListsGeneration();
    if (gen != s_gen) {
        s_cache.clear();
        s_gen = gen;
    }
    auto it = s_cache.find(to);
    bool sel;
    if (it != s_cache.end())
        sel = it->second;
    else {
        std::vector<const void*> seen;
        sel = ListAssignsThis(&to->command_list, seen) || ListAssignsThis(&to->post_command_list, seen);
        s_cache.emplace(to, sel);
    }
    LogSelClass(to, sel);
    return sel;
}

// Its textures are not the ones to show yet, see MiraPort::AskForTextures. One that is switched off matches nothing.
bool AboutToCome(const TextureOverride* to)
{
    return MiraPort::PartOf(*to) == MiraPort::Part::Rehearses;
}

bool (*g_textures_off)(const std::wstring& ns) = nullptr; // SetTexturesOff; under EngineLock
bool g_textures_off_new = false;

bool ModSwitchedOff(const TextureOverride* to)
{
    static std::unordered_map<const TextureOverride*, const float*> s_switch;
    static unsigned s_gen = ~0u;
    static const float kOff = 0.f;
    const unsigned gen = LoadGeneration();
    if (gen != s_gen || g_textures_off_new) {
        s_switch.clear();
        s_gen = gen;
        g_textures_off_new = false;
    }
    auto it = s_switch.find(to);
    if (it == s_switch.end()) {
        const float* v = nullptr;
        const std::wstring& sec = to->ini_section; // TextureOverride\<namespace>\<name>
        const size_t a = sec.find(L'\\');
        const size_t b = sec.rfind(L'\\');
        if (a != std::wstring::npos && b != std::wstring::npos && b > a) {
            const std::wstring ns = sec.substr(a + 1, b - a - 1);
            std::wstring key = L"$\\" + ns + L"\\mod_enabled";
            for (auto& ch : key) ch = LowerCase(ch);
            auto vi = command_list_globals.find(key);
            if (vi != command_list_globals.end()) v = &vi->second.fval;
            if (g_textures_off && g_textures_off(ns)) v = &kOff;
        }
        if (v && v != &kOff) MigotoPort::g_selection_watch.WatchVar(v);
        it = s_switch.emplace(to, v).first;
    }
    return it->second && *it->second == 0.f;
}

bool PureSelectList(CommandList* cl, std::vector<CustomResource*>& srcs, std::vector<const float*>& vars, int runs)
{
    if (!cl) return true;
    if (cl->ResolveCommandList() != cl) return false;
    for (const auto& cmd : cl->commands) {
        CommandListCommand* c = MigotoPort::g_command_observer.Unwrap(cmd.get());
        if (auto* ic = known_cast<IfCommand*>(c)) {
            const MigotoPort::ExpressionReads reads = MigotoPort::g_command_observer.Reads(cmd.get());
            if (!reads.only_vars) return false;
            vars.insert(vars.end(), reads.vars.begin(), reads.vars.end());
            if (!PureSelectList(ic->true_commands_pre.get(), srcs, vars, runs) ||
                !PureSelectList(ic->true_commands_post.get(), srcs, vars, runs) ||
                !PureSelectList(ic->false_commands_pre.get(), srcs, vars, runs) ||
                !PureSelectList(ic->false_commands_post.get(), srcs, vars, runs))
                return false;
            continue;
        }
        if (auto* re = known_cast<RunExplicitCommandList*>(c)) {
            if (runs >= 8 || !re->command_list_section) return false;
            if (!PureSelectList(&re->command_list_section->command_list, srcs, vars, runs + 1) ||
                !PureSelectList(&re->command_list_section->post_command_list, srcs, vars, runs + 1))
                return false;
            continue;
        }
        auto* rc = known_cast<ResourceCopyOperation*>(c);
        if (!rc || rc->dst.type != ResourceCopyTargetType::THIS_RESOURCE) return false;
        if (rc->src.type == ResourceCopyTargetType::EMPTY) continue;
        const int opts = (int)rc->options;
        const int ref_ok = (int)ResourceCopyOptions::REFERENCE | (int)ResourceCopyOptions::UNLESS_NULL;
        if (rc->src.type != ResourceCopyTargetType::CUSTOM_RESOURCE || rc->src.custom_resource_pool ||
            rc->src.pool_dynamic_index_expression ||
            rc->src.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE ||
            !(opts & (int)ResourceCopyOptions::REFERENCE) || (opts & ~ref_ok))
            return false;
        CustomResource* cr = rc->src.GetCustomResource(nullptr);
        if (!cr) return false;
        srcs.push_back(cr);
    }
    return true;
}

void SelectionWrites(CommandList* cl, std::vector<CommandListVariable*>& vars, std::vector<int>& params, int depth)
{
    if (!cl || depth > 8) return;
    for (const auto& cmd : cl->ResolveCommandList()->commands) {
        CommandListCommand* c = MigotoPort::g_command_observer.Unwrap(cmd.get());
        if (auto* va = known_cast<VariableAssignment*>(c)) {
            if (va->var) vars.push_back(va->var);
        } else if (auto* po = known_cast<ParamOverride*>(c)) {
            if (po->param_idx >= 0) params.push_back(po->param_idx);
        } else if (auto* ic = known_cast<IfCommand*>(c)) {
            SelectionWrites(ic->true_commands_pre.get(), vars, params, depth + 1);
            SelectionWrites(ic->true_commands_post.get(), vars, params, depth + 1);
            SelectionWrites(ic->false_commands_pre.get(), vars, params, depth + 1);
            SelectionWrites(ic->false_commands_post.get(), vars, params, depth + 1);
        } else if (auto* re = known_cast<RunExplicitCommandList*>(c)) {
            if (!re->command_list_section) continue;
            SelectionWrites(&re->command_list_section->command_list, vars, params, depth + 1);
            SelectionWrites(&re->command_list_section->post_command_list, vars, params, depth + 1);
        }
    }
}

struct SelSnap {
    ID3D11Resource* res;
    bool is_null;
};
struct SelEntry {
    bool pure = false;
    std::vector<CustomResource*> srcs;
    unsigned gen = 0;
    ID3D11Resource* pre = nullptr;
    ID3D11Resource* post = nullptr;
    std::vector<SelSnap> snap;
    std::vector<CommandListVariable*> writes; // an impure list's `$var =` targets: put back after each selection,
    std::vector<int> param_writes; // and its `xN =` ini params -- DX11 runs these lists only in draws
    CustomResource* pre_loading = nullptr; // what `this` got while it still loads, when nothing loaded did
    CustomResource* post_loading = nullptr;
};

SelEntry& SelEntryOf(TextureOverride* to)
{
    static std::unordered_map<const TextureOverride*, SelEntry> s_sel;
    static uint64_t s_gen = ~0ull;
    const uint64_t gen = ListsGeneration();
    if (gen != s_gen) {
        s_sel.clear();
        s_gen = gen;
    }
    auto it = s_sel.find(to);
    if (it != s_sel.end()) return it->second;
    SelEntry e;
    std::vector<const float*> vars;
    e.pure =
        PureSelectList(&to->command_list, e.srcs, vars, 0) && PureSelectList(&to->post_command_list, e.srcs, vars, 0);
    if (!e.pure) {
        e.srcs.clear();
        SelectionWrites(&to->command_list, e.writes, e.param_writes, 0);
        SelectionWrites(&to->post_command_list, e.writes, e.param_writes, 0);
        if (logger::enabled(1) && (!e.writes.empty() || !e.param_writes.empty()))
            logger::write(
                "SELWRITES %ls: choosing its texture writes %zu variable(s) and %zu ini param(s) -- put back after "
                "each choice, as DX11 runs this list only in the draws that bind the texture",
                to->ini_section.c_str(), e.writes.size(), e.param_writes.size());
    } else {
        for (const float* v : vars) MigotoPort::g_selection_watch.WatchVar(v);
        for (CustomResource* cr : e.srcs) MigotoPort::g_selection_watch.WatchRes(cr);
    }
    return s_sel.emplace(to, std::move(e)).first->second;
}

bool SnapHolds(const SelEntry& e)
{
    if (e.snap.size() != e.srcs.size()) return false;
    for (size_t i = 0; i < e.srcs.size(); ++i)
        if (e.srcs[i]->resource != e.snap[i].res || e.srcs[i]->is_null != e.snap[i].is_null) return false;
    return true;
}

struct SelLoading {
    CustomResource* res = nullptr;
    unsigned gen = 0;
};
thread_local SelLoading t_sel_loading; // PortApi::SelectionLoading

void TakeList(ID3D11Resource* slot, CustomResource* slot_loading, ID3D11Resource*& picked, CustomResource*& loading)
{
    if (slot) {
        picked = slot;
        loading = nullptr;
    } else if (slot_loading) {
        loading = slot_loading;
    }
}

bool RunSelection(TextureOverride* to, ID3D11Resource*& picked, CustomResource*& loading)
{
    SelEntry& e = SelEntryOf(to);
    if (G->analyse_frame) MigotoPort::g_selection_watch.BumpInputs();
    const unsigned gen = MigotoPort::g_selection_watch.InputsGen();
    const bool memo = e.pure && !G->analyse_frame && !MigotoPort::g_command_observer.Any() &&
        to->command_list.ResolveCommandList() == &to->command_list &&
        to->post_command_list.ResolveCommandList() == &to->post_command_list;
    if (memo && e.gen == gen && SnapHolds(e)) {
        TakeList(e.pre, e.pre_loading, picked, loading);
        TakeList(e.post, e.post_loading, picked, loading);
        return true;
    }
    const bool keep = !e.writes.empty() || !e.param_writes.empty();
    std::vector<float> vars_were;
    std::vector<DirectX::XMFLOAT4> params_were;
    if (keep) {
        vars_were.reserve(e.writes.size());
        for (const CommandListVariable* v : e.writes) vars_were.push_back(v->fval);
        params_were.reserve(e.param_writes.size());
        for (const int p : e.param_writes)
            params_were.push_back(p < (int)G->iniParams.size() ? G->iniParams[p] : DirectX::XMFLOAT4{});
    }
    ID3D11Resource* slot = nullptr;
    MigotoPort::g_command_observer.ClearThisLoading();
    RunResourceCommandList(&g_dev, &g_ctx, &to->command_list, &slot, false);
    e.pre = slot;
    e.pre_loading = slot ? nullptr : MigotoPort::g_command_observer.ThisLoading();
    TakeList(e.pre, e.pre_loading, picked, loading);
    slot = nullptr;
    MigotoPort::g_command_observer.ClearThisLoading();
    RunResourceCommandList(&g_dev, &g_ctx, &to->post_command_list, &slot, true);
    e.post = slot;
    e.post_loading = slot ? nullptr : MigotoPort::g_command_observer.ThisLoading();
    TakeList(e.post, e.post_loading, picked, loading);
    e.gen = 0;
    if (keep) {
        for (size_t i = 0; i < e.writes.size(); ++i) e.writes[i]->fval = vars_were[i];
        for (size_t i = 0; i < e.param_writes.size(); ++i)
            if (e.param_writes[i] < (int)G->iniParams.size()) G->iniParams[e.param_writes[i]] = params_were[i];
    }
    if (!memo) return false;
    e.snap.resize(e.srcs.size());
    for (size_t i = 0; i < e.srcs.size(); ++i) e.snap[i] = SelSnap{ e.srcs[i]->resource, e.srcs[i]->is_null };
    e.gen = gen;
    return true;
}

bool EqNoCase(const wchar_t* a, const wchar_t* b, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        wchar_t x = a[i];
        wchar_t y = b[i];
        if (x == y) continue;
        if (x >= 0x80 || y >= 0x80) {
            if (_wcsnicmp(a + i, b + i, 1) != 0) return false;
            continue;
        }
        if (x >= L'A' && x <= L'Z') x += L'a' - L'A';
        if (y >= L'A' && y <= L'Z') y += L'a' - L'A';
        if (x != y) return false;
    }
    return true;
}

} // namespace

bool TextureOverrideAssignsThis(TextureOverride* to)
{
    std::vector<const void*> seen;
    return to && (ListAssignsThis(&to->command_list, seen) || ListAssignsThis(&to->post_command_list, seen));
}

namespace {

void ListReadVars(const CommandList* cl, std::vector<const float*>& vars, std::vector<const void*>& seen)
{
    if (!cl) return;
    for (const auto& cmd : cl->commands) {
        CommandListCommand* c = MigotoPort::g_command_observer.Unwrap(cmd.get());
        const MigotoPort::ExpressionReads reads = MigotoPort::g_command_observer.Reads(cmd.get());
        vars.insert(vars.end(), reads.vars.begin(), reads.vars.end());
        if (auto* ic = known_cast<IfCommand*>(c)) {
            ListReadVars(ic->true_commands_pre.get(), vars, seen);
            ListReadVars(ic->true_commands_post.get(), vars, seen);
            ListReadVars(ic->false_commands_pre.get(), vars, seen);
            ListReadVars(ic->false_commands_post.get(), vars, seen);
        } else if (auto* re = known_cast<RunExplicitCommandList*>(c)) {
            ExplicitCommandListSection* s = re->command_list_section;
            if (!s || std::find(seen.begin(), seen.end(), (const void*)s) != seen.end()) continue;
            seen.push_back(s);
            ListReadVars(&s->command_list, vars, seen);
            ListReadVars(&s->post_command_list, vars, seen);
        }
    }
}

} // namespace

void TextureOverrideReadVars(TextureOverride* to, std::vector<const float*>& vars)
{
    if (!to) return;
    std::vector<const void*> seen;
    ListReadVars(&to->command_list, vars, seen);
    ListReadVars(&to->post_command_list, vars, seen);
}

void ListRunsMark()
{
    std::lock_guard<std::mutex> l(g_list_runs_mtx);
    g_list_runs.clear();
    g_list_runs_on.store(true, std::memory_order_relaxed);
}

void ListRunsStop()
{
    g_list_runs_on.store(false, std::memory_order_relaxed);
}

void ListRunsReport(FILE* f, int frames)
{
    if (frames <= 0) return;
    std::vector<ListRuns> rows;
    {
        std::lock_guard<std::mutex> l(g_list_runs_mtx);
        rows.reserve(g_list_runs.size());
        for (const auto& kv : g_list_runs) rows.push_back(kv.second);
    }
    std::sort(rows.begin(), rows.end(), [](const ListRuns& a, const ListRuns& b) { return a.ns > b.ns; });
    const double per = 1.0 / (double)frames;
    std::fprintf(f, "\nMOD SCRIPTS BY SECTION / frame -- time inside each, with what it calls\n");
    std::fprintf(f, "  %8s %8s  %s\n", "ms", "runs", "section");
    for (size_t i = 0; i < rows.size() && i < 25; ++i) {
        const ListRuns& r = rows[i];
        std::fprintf(f, "  %8.3f %8.1f  %ls%s\n", (double)r.ns / 1e6 * per, r.runs * per, r.name.c_str(),
            r.post ? " (post)" : "");
    }
}

void SetTexturesOff(bool (*off)(const std::wstring& ns))
{
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    g_textures_off = off;
    g_textures_off_new = true;
    MigotoPort::g_selection_watch.BumpInputs();
}

ID3D12Resource* SelectTextureOverride(uint32_t texture_hash, bool* cacheable)
{
    if (cacheable) *cacheable = true;
    t_sel_loading = {};
    if (!TextureOverrideHashKnown(texture_hash)) return nullptr; // no section: cannot select, no lock
    PROF(PL_TexSel_Engine);
    std::unique_lock<EngineMutex> engine_lk(EngineLock(), std::defer_lock);
    {
        PROF(PL_TexSel_Lock);
        engine_lk.lock();
    }
    if (!g_loaded) return nullptr;
    TextureOverrideMatches matches;
    FindTextureOverridesByHash(texture_hash, &matches, nullptr); // exact hash only
    if (matches.empty()) return nullptr;

    ID3D11Resource* picked = nullptr;
    CustomResource* loading = nullptr;
    for (TextureOverride* to : matches) {
        if (AboutToCome(to) || !SelectsResource(to) || ModSwitchedOff(to)) continue;
        if (!RunSelection(to, picked, loading) && cacheable) *cacheable = false;
    }
    if (!picked) {
        if (loading) t_sel_loading = SelLoading{ loading, LoadGeneration() };
        return nullptr;
    }

    MigotoPort::WrapResource* wr = MigotoPort::AsWrapResource(picked);
    return wr ? wr->dx12 : nullptr;
}

static bool SectionInNs(const std::wstring& sec, const wchar_t* ns, size_t nlen)
{
    static const wchar_t kPrefix[] = L"TextureOverride\\";
    constexpr size_t plen = _countof(kPrefix) - 1;
    return sec.size() > plen + nlen && EqNoCase(sec.c_str(), kPrefix, plen) && EqNoCase(sec.c_str() + plen, ns, nlen) &&
        sec[plen + nlen] == L'\\';
}

ID3D12Resource* SelectTextureOverrideNs(uint32_t texture_hash, const wchar_t* ns, bool* cacheable)
{
    if (cacheable) *cacheable = true;
    t_sel_loading = {};
    if (!ns || !*ns) return SelectTextureOverride(texture_hash, cacheable);
    if (!TextureOverrideHashKnown(texture_hash)) return nullptr;
    PROF(PL_TexSel_Engine);
    std::unique_lock<EngineMutex> engine_lk(EngineLock(), std::defer_lock);
    {
        PROF(PL_TexSel_Lock);
        engine_lk.lock();
    }
    if (!g_loaded) return nullptr;
    TextureOverrideMatches matches;
    FindTextureOverridesByHash(texture_hash, &matches, nullptr);
    if (matches.empty()) return nullptr;

    bool own = false;
    bool own_ran = false;
    ID3D11Resource* picked = nullptr;
    CustomResource* loading = nullptr;
    const size_t nlen = wcslen(ns);
    for (TextureOverride* to : matches) {
        if (!SectionInNs(to->ini_section, ns, nlen)) continue;
        own = true;
        if (AboutToCome(to) || !SelectsResource(to) || ModSwitchedOff(to)) continue;
        own_ran = true;
        if (!RunSelection(to, picked, loading) && cacheable) *cacheable = false;
    }
    if (!own) return SelectTextureOverride(texture_hash, cacheable);
    if (!picked && loading) {
        t_sel_loading = SelLoading{ loading, LoadGeneration() };
        return nullptr;
    }
    if (!picked && !own_ran) return nullptr;
    if (!picked) {
        const bool own_cacheable = !cacheable || *cacheable;
        ID3D12Resource* const others = SelectTextureOverride(texture_hash, cacheable);
        if (cacheable && !own_cacheable) *cacheable = false;
#ifdef WWMI_DEBUG
        static std::unordered_map<uint64_t, bool> s_logged;
        const uint64_t log_key = ((uint64_t)std::hash<std::wstring>{}(ns) << 32) ^ texture_hash;
        auto logged = s_logged.find(log_key);
        if (logged == s_logged.end() || logged->second != (others != nullptr)) {
            s_logged[log_key] = others != nullptr;
            logger::write("TEXSEL-OTHERS hash=%08x ns='%ls': its own section(s) select nothing; %s", texture_hash, ns,
                others ? "another mod's section gives the texture, as on DX11" : "no other section gives one");
        }
#endif
        return others;
    }
    MigotoPort::WrapResource* wr = MigotoPort::AsWrapResource(picked);
    return wr ? wr->dx12 : nullptr;
}

const void* SelectionLoading(unsigned* gen)
{
    if (gen) *gen = t_sel_loading.gen;
    return t_sel_loading.res;
}

uint32_t SwitchOfResource(const wchar_t* res_fq)
{
    if (!res_fq || !*res_fq) return 0;
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    if (!g_loaded) return 0;
    static std::unordered_map<const CustomResource*, uint32_t> s_switch;
    static uint64_t s_gen = ~0ull;
    static bool s_part = false; // not of Mods that were about to come on: once more when they are there
    const uint64_t gen = ListsGeneration();
    if (gen != s_gen && (s_part || gen >> 32 != s_gen >> 32)) {
        s_switch.clear();
        s_gen = gen;
        s_part = false;
        const auto t0 = std::chrono::steady_clock::now();
        size_t sections = 0;
        for (auto& [hash, tos] : G->mTextureOverrideMap)
            for (TextureOverride& to : tos) {
                if (AboutToCome(&to)) {
                    s_part = true;
                    continue;
                }
                const SelEntry& e = SelEntryOf(&to);
                std::vector<const CustomResource*> distinct(e.srcs.begin(), e.srcs.end());
                std::sort(distinct.begin(), distinct.end());
                distinct.erase(std::unique(distinct.begin(), distinct.end()), distinct.end());
                if (distinct.size() < 2) continue;
                ++sections;
                for (const CustomResource* cr : distinct) s_switch.emplace(cr, hash);
            }
        logger::write(
            "RFX-SWITCHES gen=%u: %zu [TextureOverride] section(s) switch among %zu resource(s), found in %.2f ms",
            LoadGeneration(), sections, s_switch.size(),
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    }
    auto it = customResources.find(res_fq);
    if (it == customResources.end()) return 0;
    auto sw = s_switch.find(&it->second);
    return sw == s_switch.end() ? 0 : sw->second;
}

void TextureOverrideSection(uint32_t texture_hash, wchar_t* out, size_t out_chars)
{
    if (!out || !out_chars) return;
    out[0] = 0;
    if (!g_loaded || !TextureOverrideHashKnown(texture_hash)) return;
    std::lock_guard<EngineMutex> engine_lk(EngineLock());
    TextureOverrideMatches matches;
    FindTextureOverridesByHash(texture_hash, &matches, nullptr); // exact hash only
    if (matches.empty()) return;
    wcsncpy_s(out, out_chars, matches[0]->ini_section.c_str(), _TRUNCATE);
}

} // namespace PortApi
