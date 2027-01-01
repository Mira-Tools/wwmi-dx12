#pragma once

#include <d3d12.h>
#include <cstdint>
#include <cstddef>
#include <cstdio>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <span>

#include "regex_insert.h"

class FrameAnalysisContext;
struct InitialTexturesSnapshot;
struct ID3D11Resource;
struct RegexBody;
namespace MigotoPort {
struct ModPipeline;
struct GameRegister;
}

namespace PortApi {

bool Load(const wchar_t* ini_root);
void SaveSettingsOnExit();

void SetFrameContext(ID3D12Device* dev, ID3D12GraphicsCommandList* cl, ID3D12CommandQueue* queue, unsigned rt_width,
    unsigned rt_height, DXGI_FORMAT rt_format, DXGI_FORMAT ds_format, ID3D12Resource* back_buffer,
    D3D12_RESOURCE_STATES back_buffer_state, void (*restore_game_state)(void*), void* restore_user = nullptr);
void SetGameWindow(void* hwnd);

class DrawListScope {
public:
    DrawListScope(ID3D12GraphicsCommandList* cl, void (*restore_game_state)(void*), void* restore_user,
        int (*vs_cb_root)(void*, unsigned) = nullptr, void* vs_cb_root_user = nullptr);
    ~DrawListScope();
    // The formats of the game's bound targets, which a section's draw with no target of its own draws into.
    void Targets(DXGI_FORMAT rt_format, DXGI_FORMAT ds_format);
    // `bb` for this scope: the game's bound render target when it is a swap-chain buffer, the one this list presents;
    // otherwise none. False when it is not one.
    bool BackBuffer(ID3D12Resource* game_rt0);
    // The game's bindings, for the vs/ps registers a section reads and does not set from here on
    // (MigotoPort::GameBindings). reads_*: the texture registers that publish_srv may have something for, 128 bits each.
    void Inherit(bool (*descriptor)(void* user, char stage, char kind, unsigned reg, unsigned cb_bytes,
                     D3D12_CPU_DESCRIPTOR_HANDLE dst),
        void (*publish_srv)(void* user, char stage, unsigned slot), const uint64_t* reads_vs, const uint64_t* reads_ps,
        ID3D12PipelineState* (*pipeline)(void* user, const MigotoPort::ModPipeline& mp),
        bool (*vertex_registers)(void* user, std::vector<MigotoPort::GameRegister>& out), void* user);
    // If the replacement draw could not be recorded, keep the game's draw even with handling = skip.
    bool Undrawn() const;
    DrawListScope(const DrawListScope&) = delete;
    DrawListScope& operator=(const DrawListScope&) = delete;
private:
    std::unique_ptr<InitialTexturesSnapshot> textures_;
    std::unique_ptr<InitialTexturesSnapshot>* previous_textures_;
};

// Runs [Present] pre, input, transitions and config updates on the same command list, in DX11 order.
void PresentPre();
// fn runs right after their [Constants] (each load and reload), before any other list: under the engine lock.
void SetAfterConstants(void (*fn)());
void PresentPost();
// A present no game frame came before (frame generation): [Present] and its post list again for what they draw --
// no copy, compute or UAV clear, and every variable and ini param back as it was.
void PresentRedraw();
// Whether redraws can follow the steps (presents from another thread than the game's): only then does a step keep
// the values its [Present] started from.
void SetRedrawInputs(bool wanted);

unsigned TakeRefusedNoCl();

void SetKeyGate(bool (*fn)(const wchar_t* ns, const wchar_t* section));

struct DrawInfo {
    unsigned vertex_count = 0;
    unsigned index_count = 0;
    unsigned instance_count = 0;
    unsigned first_vertex = 0;
    unsigned first_index = 0;
    unsigned first_instance = 0;
    bool indexed = true;
    bool dispatch = false;
    unsigned thread_group_x = 0;
    unsigned thread_group_y = 0;
    unsigned thread_group_z = 0;
    bool skip = false;

    bool is_pixel_shader = false;
    uint64_t partner_shader_hash = 0;
    bool depth_active = false;
    bool depth_known = false; // false = caller did not say; the filter then does nothing
    uint32_t srv_gen_at_entry = 0;
    uint64_t pso = 0;
};

// [ShaderOverride] dispatch by shader hash. Returns true if a section matched and ran.
bool DispatchShaderOverride(uint64_t shader_hash, DrawInfo* draw);

inline constinit thread_local bool t_posts_queued = false; // this thread's, either stage
void RunQueuedPosts();
inline void RunPendingPost()
{
    if (t_posts_queued) RunQueuedPosts();
}

// Post lists queued while one is alive run after every other queued one: the GS and PS [ShaderOverride]s, whose
// posts theirs run after the VS stage's, and so after the texture overrides WWMI's `CheckTextureOverride = vb0` on
// every vertex shader fires (HackerContext.cpp AfterDraw, ShaderRegex.cpp link_command_lists_and_filter_index).
class LateStagePost {
public:
    LateStagePost();
    ~LateStagePost();
    LateStagePost(const LateStagePost&) = delete;
    LateStagePost& operator=(const LateStagePost&) = delete;

private:
    bool was_;
};

// [ShaderOverride] membership.
bool ShaderOverrideMatches(uint64_t shader_hash);
// Changes whenever the set ShaderOverrideMatches reads is rebuilt (each parse); never reused.
uint64_t OverrideHashesVersion();
// The section that first declared this shader hash (their first_ini_section), for identification.
void ShaderOverrideSection(uint64_t shader_hash, wchar_t* out, size_t out_chars);

// Hold EngineScope through publication and execution of the corresponding command lists.
void SetBoundShader(char stage, uint64_t ini_hash);
// The texture registers the pixel shader of that hash reads (t0..t127), for their per-draw texture snapshot and
// ps->srv_* queries; not `known`: t0..t8. Every bound pixel shader needs it: theirs asserts on one without.
void SetPixelShaderTextures(uint64_t ini_hash, uint64_t lo, uint64_t hi, bool known);
// A nested draw gets its own filter snapshot and leaves the outer draw's call number intact.
class DrawCallScope {
public:
    DrawCallScope();
    ~DrawCallScope();
    DrawCallScope(const DrawCallScope&) = delete;
    DrawCallScope& operator=(const DrawCallScope&) = delete;
private:
    unsigned previous_;
};
// [Filter] match_dhash: the dHash of a game texture's mip as XXMI computes it; `out` null asks only whether it is known.
using TextureDHashFn = bool (*)(ID3D12Resource* res, unsigned mip, unsigned view_format, uint64_t* out);
// The mips of a game texture whose dHash is known, bit m for mip m.
using TextureDHashMipsFn = unsigned (*)(ID3D12Resource* res);
void SetTextureDHash(TextureDHashFn fn, TextureDHashMipsFn mips);
// Whether a [Filter] may ask for a game texture's dHash: until the mods are parsed, and from the first parse that
// loaded a [Filter] on. Any thread.
bool TextureDHashesWanted();

float BoundShaderFilter(char stage, uint64_t* out_hash, int* out_have_handle, int* out_in_mshaders);

void RegisterShaderHash(uint64_t ini_hash);

// A shader the add-on patches itself in place of [ShaderRegex<group>] of namespace `ns`: that group's filter_index
// and command lists are linked to it, as their regex match links them (filter_index for `ps == x`).
bool LinkShaderRegexGroup(uint64_t ini_hash, const wchar_t* ns, const wchar_t* group);
bool ShaderRegexLinked(uint64_t ini_hash);
bool ShaderRegexGroupLoaded(const wchar_t* ns, const wchar_t* group); // ... and its Mod is on
bool ShaderRegexGroupOff(const wchar_t* ns, const wchar_t* group); // loaded, but its Mod is switched off
// The groups at these places in the engine's index belong to Mods that were switched off or on. Engine lock held.
void ShaderRegexSwitched(std::span<const uint32_t> groups);
// Another number once one of them changes the code of shaders: what is planned for these has to be looked at again.
unsigned ShaderRegexSwitches();
std::unordered_set<std::wstring> ShaderRegexGroupsOff(); // of these, by their sections

// Mods' [ShaderRegex*] groups, run on the DX11 view of the game's shaders (rabbitfx/regex_shaders). Unknown until the
// mods are parsed; then whether the last parse loaded a group that selects shaders without changing their code, and
// that parse's serial. Any thread.
enum class ShaderRegexState { Unknown, No, Off, Yes }; // Off: groups are loaded, A29 is off
// A29, live. Off: what ShaderRegexSelect linked is taken off the shaders again, nothing more is matched or patched,
// and a [CustomShader] with only a pixel shader is not drawn on the game's vertex shader. On: everything is matched
// again. The groups are parsed either way.
// Absent setting: allow only a draw-local texture mask, without enabling global A29.
void EnableShaderRegex(bool on, bool auto_masks = false);
unsigned ShaderRegexMaskSlot();
// Scope the two-atlas rule to the namespace which actually registered it.
bool StarCoverageFor(const wchar_t* ns);
bool ShaderRegexStageWanted(char stage);
bool ShaderRegexEnabled();
ShaderRegexState ShaderRegexWanted(unsigned* serial);
struct ShaderRegexInput {
    uint64_t hash;
    char stage; // 'v', 'p', 'c'
    const std::string* view;
    const RegexBody* body; // what its instructions read (regex_body.h)
    uint64_t paired = 0; // the DX11 shader a .shaderpairs line names for it, 0 = none
};
// Each group whose patterns all match a shader's view, or match its declarations and read what its body reads
// (regex_fit.h), and that changes no code, has its command lists and filter_index linked to the shader, as a match
// links them on DX11: to its DX11 partner when a [ShaderOverride] has that one's hash, where DX11 has both. False when the mods were parsed again since `serial`, or A29 went off: nothing was linked.
bool ShaderRegexSelect(const ShaderRegexInput* shaders, size_t n, unsigned serial);
// A code-changing group's patch of one pixel shader: 3DMigoto's own patch of its view, read back as an insert.
struct ShaderRegexPatch {
    uint64_t hash = 0;
    std::wstring group; // the ini section
    std::string key_text; // its patterns, replaces and declarations: what a cached result was built from
    RegexInsert insert;
    std::string why; // not empty: the patch has no place the translator knows (RegexInsertFromPatch)
};
bool StarCoveragePlan(unsigned serial, ShaderRegexPatch& patch);
// Every pixel shader's patches, group by group in 3DMigoto's order, each on the view the previous one patched.
// Nothing is linked: a group's command lists wait for its patch to be drawn. False when the mods were parsed again
// since `serial`.
bool ShaderRegexPlan(const ShaderRegexInput* shaders, size_t n, unsigned serial, std::vector<ShaderRegexPatch>& out,
    unsigned mask_slot = 0);

int DispatchTextureOverride(uint32_t texture_hash, DrawInfo* draw);

bool RunSectionByName(const wchar_t* fq_section, DrawInfo* draw);
bool RunSectionThenPost(const wchar_t* fq_section, DrawInfo* draw);
// A section that is run again and again, looked up by its name once per load. Used under the engine lock.
struct NamedSection {
    std::wstring name;
    unsigned generation = ~0u; // the load the two below are of (LoadGeneration)
    void* texture_override = nullptr;
    void* command_list = nullptr;
};
bool RunSectionThenPost(NamedSection& section, DrawInfo* draw);

// Does a section of that name exist? The name index behind it is built once per load generation.
bool HasSection(const wchar_t* fq_section);

// Of a global section, such as [Rendering].
bool GetSectionValue(const wchar_t* fq_section, const wchar_t* key, wchar_t* out, size_t out_chars);

// Whether a [TextureOverride] section has a condition on the bound vs, ps or cs.
bool SectionReadsPipelineState(const wchar_t* fq_section);

// The text of the scripts is let go once the parse observer (SetParseObserver) is done: these three answer in it only.
void ForEachSectionKey(
    const wchar_t* fq_section, void (*cb)(const wchar_t* key, const wchar_t* val, void* user), void* user);

void ForEachSectionLine(const wchar_t* fq_section, void (*cb)(const wchar_t* line, void* user), void* user);

bool SectionFolder(const wchar_t* fq_section, wchar_t* out, size_t out_chars);

void ForEachSectionInNs(const wchar_t* ns, void (*cb)(const wchar_t* fq_section, void* user), void* user);

void GetIniParams(float* out_rgba, int texels);
bool GetIniParam(unsigned texel, float out_rgba[4]);

// exact_width: dx11_byte_width is the buffer's real size, not a stand-in (see WrapResource::exact_width).
// one_object: the game has one lasting buffer here on DX11, so `@vs-cbN` stays the same even while an ini holds it.
void PushGameConstantBuffer(char stage, unsigned slot, ID3D12Resource* res, unsigned long long gpu_va,
    unsigned dx11_byte_width, unsigned copy = 0, bool exact_width = false, bool one_object = false);

void PushGameConstantBufferRecord(
    char stage, unsigned slot, ID3D12Resource* res, unsigned long long gpu_va, unsigned dx11_byte_width);
bool PipeStateCbBound(char stage, unsigned slot);

int PushGameTexture(char stage, unsigned slot, ID3D12Resource* res, unsigned content_hash, unsigned view_format = 0);
// Clears <stage>-tN only while it still holds what PushGameTexture put there.
void UnpushGameTexture(char stage, unsigned slot);
// A game buffer read through an SRV at <stage>-tN, as a D3D11 buffer view; res null clears it while it is ours.
int PushGameBufferSrv(char stage, unsigned slot, ID3D12Resource* res, unsigned long long gpu_va, unsigned byte_width);
// Every compute register emptied for a dump of the game's own call, which on DX11 replaces what an ini left there; the
// binds come back when this goes. Whatever is published in between has to be cleared first.
class ComputeBindsAside {
public:
    ComputeBindsAside();
    ~ComputeBindsAside();
    ComputeBindsAside(const ComputeBindsAside&) = delete;
    ComputeBindsAside& operator=(const ComputeBindsAside&) = delete;

private:
    struct Binds;
    std::unique_ptr<Binds> binds_;
};
// Some [TextureOverride] section is keyed on this hash (true before the first parse).
bool TextureHashHasSections(uint32_t hash);

void PushGameVertexBuffer(unsigned slot, ID3D12Resource* res, unsigned long long gpu_va, unsigned dx11_byte_width,
    unsigned stride, unsigned offset);

void PushGameIndexBuffer(ID3D12Resource* res, unsigned long long gpu_va_base, unsigned dx11_byte_width,
    unsigned index_bytes, unsigned offset);

bool PipeStateVbBound(unsigned slot);

enum PushUavResult {
    kPushUavPublished = 0, // bound at cs-uN; `cs-u0` is now answerable
    kPushUavCleared = 1, // res was null: slot cleared, as asked
    kPushUavOverMod = 2, // published OVER a mod's UAV an earlier list left there
    kPushUavNoContext = 3, // no pass-through context: the setter would have done nothing
    kPushUavNotLoaded = 4, // ini engine not loaded
    kPushUavBadSlot = 5, // slot >= kMaxUAV
    kPushUavNotUavResource = 6, // res lacks ALLOW_UNORDERED_ACCESS: a view of it removes the device; nothing changed
};
// PushGameTexture's exits.
enum PushTexResult {
    kPushTexPublished = 0, // bound at <stage>-tN
    kPushTexOverMod = 1, // published OVER a mod's `ps-tN =` bind: on DX12 the game's PSO never read it
    kPushTexNotLoaded = 2, // ini engine not loaded
    kPushTexBadSlot = 3, // unknown stage, or slot >= kMaxSRV
};
unsigned BridgeStackDepth();

unsigned GameBufferHashSearch(unsigned byte_width, unsigned ini_stride, bool* out_ambiguous);

void ForEachTextureOverrideConfig(
    void (*cb)(unsigned hash, int byte_width, int num_elements, int match_priority, const wchar_t* section, void* user),
    void* user);
bool AllowBufferResize();

int PushGameComputeUav(unsigned slot, ID3D12Resource* res, unsigned byte_width, unsigned long long gpu_va);

bool GetShimVertexBuffer(unsigned slot, void** out_res, unsigned long long* out_va, unsigned* out_size,
    unsigned* out_stride, unsigned* out_state);

unsigned GameComputeUavBufferHash(unsigned byte_width);

bool ModDeclaresHash(const wchar_t* ns, unsigned hash);

bool ListNests(const void* outer_section, const void* inner_section);

void ForEachBufferResize(
    void (*cb)(unsigned hash, unsigned stride, unsigned count, const wchar_t* section, void* user), void* user);

struct ShapeKeySet {
    unsigned cb;
    unsigned scale;
};
std::vector<ShapeKeySet> ModDeclaredShapeKeySets(const wchar_t* ns);

bool TextureOverrideDeclaresHash(unsigned hash);

bool ShapeKeyCallbackDeclaresHash(unsigned hash);

void PushGameDepthTarget(ID3D12Resource* res);

FrameAnalysisContext* FrameAnalysisCtx();

void PushGameRenderTarget(unsigned slot, ID3D12Resource* res);

class EngineScope {
public:
    EngineScope();
    ~EngineScope();
    EngineScope(const EngineScope&) = delete;
    EngineScope& operator=(const EngineScope&) = delete;
};

class SkelCopyScope {
public:
    SkelCopyScope(const wchar_t* ns, unsigned copy, unsigned reads); // merges into `copy`, reads `reads`' skeleton
    ~SkelCopyScope();
    SkelCopyScope(const SkelCopyScope&) = delete;
    SkelCopyScope& operator=(const SkelCopyScope&) = delete;

private:
    void* swapped_ = nullptr;
};

unsigned GameConstantBufferHash(unsigned dx11_byte_width);

unsigned Crc32c(unsigned seed, const void* data, size_t n);

bool NamespaceForIni(const wchar_t* abs_ini_path, wchar_t* out, size_t out_chars);
void ForEachModIni(
    void (*cb)(const wchar_t* abs_ini, const wchar_t* ns, const wchar_t* abs_root, void* user), void* user);

bool ResolveSection(const wchar_t* ns, const wchar_t* ns_hint2, const wchar_t* section, wchar_t* out, size_t out_chars);

// Keep the engine's draw kind and signed base vertex all the way to the command list.
// A plain draw has no instance-start argument, unlike an explicit Draw*Instanced(..., 1, ..., 0).
struct ModDraw {
    bool indexed;
    unsigned count;
    unsigned start;
    int base_vertex = 0;
    unsigned instance_count = 1;
    unsigned start_instance = 0;
    bool instanced = false;

    DrawInfo Info() const
    {
        DrawInfo di;
        di.indexed = indexed;
        di.index_count = indexed ? count : 0;
        di.vertex_count = indexed ? 0 : count;
        di.first_index = indexed ? start : 0;
        di.first_vertex = indexed ? (unsigned)base_vertex : start;
        di.instance_count = instance_count;
        di.first_instance = start_instance;
        return di;
    }

    // Plain component draws use the game's instance stream. An explicit instance range always wins.
    ModDraw ForSection(const DrawInfo& caller) const
    {
        ModDraw d = *this;
        if (!instanced) d.start_instance = caller.first_instance;
        if (indexed && count == UINT32_MAX) {
            d.count = caller.index_count;
            d.start = caller.first_index;
        }
        return d;
    }

    template <typename CommandList> void Issue(CommandList* cl) const
    {
        if (indexed)
            cl->DrawIndexedInstanced(count, instance_count, start, base_vertex, start_instance);
        else
            cl->DrawInstanced(count, instance_count, start, start_instance);
    }
};
void SetDrawCallback(void (*fn)(const ModDraw&, void* user), void* user);

void SetCommandObserver(void (*fn)(const wchar_t* ini_line, void* user), void* user);

struct ObservedCommand {
    enum class Kind { Other, RunList, ResourceCopy };
    Kind kind = Kind::Other;
    bool post = false;
    const wchar_t* run_target = nullptr; // RunList: THEIR map key, reversed out of their own index
    const void* run_explicit = nullptr;
    bool dst_is_custom = false; // ResourceCopy: dst is a [Resource*] section
    bool dst_is_srv = false; // ResourceCopy: dst is a shader-resource slot (ps-tN / vs-tN)
    bool dst_is_vb = false;
    bool dst_is_ib = false;
    bool dst_is_this = false; // ResourceCopy: `this = ...`, into the slot a texture check is looking at
    char dst_shader = 0; // 'p', 'v', 'c', ... when dst_is_srv
    unsigned dst_slot = 0;
    const wchar_t* dst_resource = nullptr;
    bool src_is_custom = false;
    const void* src_custom = nullptr; // CustomResourceName has its name; null for `= null` (an unbind, which is meaningful)
};
// It answers false for a command that is nothing to it whenever that runs. With `learns`, for the draws alone, it is not
// told of such a command again until the scripts are loaded anew, nor of a vertex or index buffer bound from a file
// that has its DX12 object; but of every command while it `waits`.
void SetTypedObserver(bool (*fn)(const ObservedCommand&, void* user), void* user, bool learns = false);
void TypedObserverWaits(bool on);
const wchar_t* CustomResourceName(const void* custom); // null for one without

void RunResolvedCommandList(const void* explicit_section, DrawInfo* draw);

ID3D12Resource* SelectTextureOverride(uint32_t texture_hash, bool* cacheable = nullptr);
ID3D12Resource* SelectTextureOverrideNs(uint32_t texture_hash, const wchar_t* ns, bool* cacheable = nullptr);
// The [Resource*] this thread's last selection assigned to `this` while it was still loading, when it selected
// nothing loaded; else null. *gen: the load generation it belongs to.
const void* SelectionLoading(unsigned* gen);
// That resource's texture once loaded, else null; *gone: it will not load (failed, or the mods were reloaded).
ID3D12Resource* LoadedSelection(const void* custom, unsigned gen, bool* gone);
// The hashes that sections of this namespace name for a texture, one or more times.
void ForEachTextureHashInNs(const wchar_t* ns, void (*cb)(uint32_t hash, void* user), void* user);
uint32_t SwitchOfResource(const wchar_t* res_fq);
struct DeferredTexture {
    std::wstring fq_name;
    std::wstring filename;
    unsigned bind_flags;
    unsigned misc_flags;
    unsigned dds_flags; // DirectX::DDS_LOADER_FLAGS: the ini's color_space
    unsigned maxsize = 0; // the loader's: mips larger than this are skipped; 0 = all
    unsigned limit = 0; // what A53 allows, which `maxsize` is within; 0 = any
    bool share = false; // one texture may stand for it and for others whose files are the same
    std::wstring shared_as{}; // the name of the texture it is part of, when that has been loaded before
    unsigned content = 0; // of a texture that several hold: what its file has to have in it (SameFiles)
};
// The first time a draw's slot asks for a .dds [Resource] not yet loaded, `sink` is offered it, on the drawing thread
// under the engine lock. Taken: the slot gets null until BringInTexture. Not taken, or no sink: it loads there, as on
// DX11.
void SetTextureDeferral(bool (*sink)(const DeferredTexture& t, void* user), void* user);
// The one background thread's: the texture offered in the load `gen` is loaded, or found loaded for another [Resource]
// with the same file, and put in its [Resource]. Adds the time spent on the engine lock.
enum class BroughtIn { No, Loaded, Shared };
BroughtIn BringInTexture(const DeferredTexture& t, unsigned gen, long long* locked);
ID3D11Resource* LoadDeferredTexture(const DeferredTexture& t);
// Of a texture that several hold: its file is still the one they have in common.
bool TextureFileUnchanged(const DeferredTexture& t);
struct SharedTextureTotals {
    unsigned sections = 0; // [Resource]s that hold a texture together with others
    unsigned textures = 0; // the textures they hold
    uint64_t saved = 0; // bytes that one each would take more
};
SharedTextureTotals SharedTexturesNow();
// This thread's section run bound a slot to a texture still loading in the background, whatever its namespace: its
// null is "not yet". Cleared as a section run starts.
// Their engine holds a list's ps-tN and cb binds back until its next draw: this sends them to our context now.
void SendHeldBinds();
void ClearBoundLoading();
bool BoundLoading();
// Every .dds [Resource*] of this namespace that holds a loaded 2D texture: how to load it again, and it (a reference
// held for the caller). One that several share comes once, by the name of the first of them.
struct LoadedTexture {
    DeferredTexture load;
    ID3D11Resource* res;
    ID3D12Resource* dx12;
    std::vector<std::wstring> namespaces; // of those that hold it
    bool whole = false; // it holds its file and nothing else, for shaders to read
    unsigned content = 0; // ... its content (SameFiles); 0 = not known
    bool made = false; // TextureMade was told of it, in this load of the inis or the one before
};
inline std::wstring NamespaceOfResource(const std::wstring& fq_name) // Resource\<namespace>\<name>
{
    const size_t a = fq_name.find(L'\\');
    const size_t b = fq_name.rfind(L'\\');
    return a == std::wstring::npos || b <= a ? std::wstring() : fq_name.substr(a + 1, b - a - 1);
}
void LoadedTexturesOf(const wchar_t* ns, std::vector<LoadedTexture>& out);
void LoadedTexturesAll(std::vector<LoadedTexture>& out); // ... of every namespace
// An empty texture made as LoadDeferredTexture would make `like`'s, with `levels` from this size down, in this format.
ID3D11Resource* CreateEmptyTexture(
    const DeferredTexture& like, unsigned width, unsigned height, DXGI_FORMAT format, unsigned levels = 1);
// The [Resource], and who shares with it, hold `fresh` instead of `was`, if they still hold `was`; the caller's
// reference on `fresh` moves in.
bool SwapTextureResource(const wchar_t* fq_name, ID3D11Resource* was, ID3D11Resource* fresh);
// ... or nothing, as before its first load: the next draw that asks for it loads it again.
bool EvictTexture(const wchar_t* fq_name, ID3D11Resource* was);
// This one holds more than its file, which took work: it stays over a reload of the inis for the [Resource]s that ask for
// the same file, as long as that is not written to. Only of those that may share one.
void TextureMade(const wchar_t* fq_name, ID3D11Resource* res);
std::unordered_set<ID3D12Resource*> TexturesKept(); // over the last reload, and not asked for yet
void ReleaseKeptTextures();
// After a batch of those: every other [Resource] that took an old texture by `= ref` holds its new one, and every view
// a resource copy cached for an old one is dropped -- a copy runs again only when its mod draws, so for a mod off
// screen the view kept the old texture alive. A null new: evicted, views only.
void ReleaseOldTextures(const std::unordered_map<ID3D11Resource*, ID3D11Resource*>& old_to_new);
// Of these ([Resource] name, its texture), the textures another [Resource] holds by `= ref`: evicting one frees nothing.
// Those that share it are let go of with it and do not count.
std::unordered_set<ID3D11Resource*> HeldByRef(const std::vector<std::pair<std::wstring, ID3D11Resource*>>& textures);

void TextureOverrideSection(uint32_t texture_hash, wchar_t* out, size_t out_chars);

void ForEachTextureOverride(void (*cb)(uint32_t hash, const wchar_t* fq_section, bool has_match_first_index,
                                const wchar_t* mod_folder, bool assigns_this, void* user),
    void* user, bool tell_assigns = true); // false: assigns_this is not asked for, which takes the most of it
void ForEachTextureRuleVar(void (*cb)(uint32_t hash, const wchar_t* fq, const float* var, void* user), void* user);

void ForEachSkipTextureOverride(void (*cb)(uint32_t hash, const wchar_t* fq_section, void* user), void* user);
// The same body rule without needing a skip: sections that only set variables, test them, or skip.
void ForEachVarTextureOverride(void (*cb)(uint32_t hash, const wchar_t* fq_section, void* user), void* user);

float GetVar(const wchar_t* fq_name, float def);
float GetVarNs(const wchar_t* ns, const wchar_t* name, float def);
bool SetVar(const wchar_t* fq_name, float value);
// Verified character-menu backdrop. Let the loaded Present lists reset their own flags.
void NoteCharacterMenu();
bool HideUiUidEnabled();
bool SetVarNs(const wchar_t* ns, const wchar_t* name, float value);
// The variable's storage, for a caller that writes it often: valid until LoadGeneration() changes.
float* VarSlotNs(const wchar_t* ns, const wchar_t* name);
void SetVarSlot(float* slot, unsigned gen, float value);
bool VarSlotHolds(const float* slot, unsigned gen, float value);
// The slot's value while gen is the live generation, else GetVarNs(ns, name, def).
float VarSlotOr(const float* slot, unsigned gen, const wchar_t* ns, const wchar_t* name, float def);

void ForEachVariable(void (*cb)(const wchar_t* fq_name, float value, bool persist, void* user), void* user);
void ForEachVariableSlot(void (*cb)(const wchar_t* fq_name, const float* slot, void* user), void* user);

ID3D12Resource* FindCustomResource(const wchar_t* fq_name);
ID3D12Resource* CustomResourceDx12(const void* custom);

struct BufferResourceInfo {
    ID3D12Resource* dx12 = nullptr;
    unsigned long long gpu_va = 0;
    unsigned byte_width = 0; // their D3D11_BUFFER_DESC.ByteWidth -- the real size
    unsigned stride = 0; // their `stride =`, else the desc's StructureByteStride
};
bool GetBufferResource(const wchar_t* fq_name, BufferResourceInfo* out);
size_t BufferInitialData(const wchar_t* fq_name, void* out, size_t cap);
// While `off` answers true for a namespace, its [TextureOverride] sections select no texture, as with $mod_enabled = 0.
void SetTexturesOff(bool (*off)(const std::wstring& ns));
// A text buffer [Resource] holds this from its next use on, whatever its ini gave it.
bool SetBufferText(const wchar_t* fq_name, const char* text);
float EngineTime(); // the ini's `time`
int KeyOf(const wchar_t* name); // the virtual key an ini names, or <= 0

void* AcquireBufferObject(const wchar_t* fq_name);
// Those of these [Resource]s that hold what their file filled them with, as before their first load: the next use
// loads them again. How many.
size_t EvictBuffers(const std::vector<std::wstring>& fq_names);

void SetParseObserver(void (*after_parse)(void* user), void* user);
void SetReloadGate(bool (*may_reload)(void* user), void* user);
void RequestReload();
double LastParseMs();

struct HeldBuffer {
    void* wrapper = nullptr;
    std::wstring fq;
};

// Or a part of them, of `parts` that make up the whole.
void ForEachCustomResource(void (*cb)(const wchar_t* fq_name, const wchar_t* filename, int type, bool substantiated,
                               ID3D12Resource* dx12, void* user),
    void* user, bool (*want)(ID3D12Resource* dx12, void* user) = nullptr, unsigned part = 0, unsigned parts = 1);

// ---- what got loaded, for the overlay and for tests -------------------------------------------
struct Stats {
    size_t command_lists = 0;
    size_t custom_shaders = 0;
    size_t custom_resources = 0;
    size_t texture_overrides = 0;
    size_t shader_overrides = 0;
    int ini_params = 0;
    bool loaded = false;
};
unsigned LoadGeneration();
void CommandCostMark();
void CommandCostReport(FILE* f, int frames);
// A report's table of sections: each one's time and how often it ran, timed from Mark to Stop.
void ListRunsMark();
void ListRunsStop();
void ListRunsReport(FILE* f, int frames);
// Every resource wrapper the shim has made. A new one can be a newly substantiated [Resource*].
long WrapResourcesCreated();
// Wrappers made plus wrappers released: moves whenever a resource the engine can name appears or goes.
long WrapChurn();
unsigned SelectionInputsGen();
// False while frame analysis or a command observer wants every selection run in full.
bool SelectionCacheOk();

Stats GetStats();

struct GpuWorkTotals {
    unsigned iniparams_updates = 0;
    unsigned full_copies = 0;
    unsigned reference_copies = 0; // every non-copy ResourceCopyOperation: binds AND `ref`
    unsigned region_copies = 0;
    unsigned inter_device_copies = 0;
    unsigned msaa_resolutions = 0;
    unsigned views_cleared = 0;
    unsigned resources_created = 0;
    unsigned pool_swaps = 0;
    unsigned max_copies_exceeded = 0;
    unsigned injected_draws = 0; // draw AND dispatch commands (CommandList.cpp DrawCommand::run)
    unsigned max_executions_exceeded = 0;
};
void GetGpuWorkTotals(GpuWorkTotals* out);

} // namespace PortApi
