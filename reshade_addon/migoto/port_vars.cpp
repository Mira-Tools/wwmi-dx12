// port_api: the engine's variables and custom resources, read and written by the addon.
#include "port_api_internal.h"
#include "port_ini.h"
#include "globals.h"
#include "IniHandler.h"
#include "CommandList.h"
#include "ResourceLoading.h"
#include "dx12_wrap.h"
#include "dx12_pipeline.h"
#include "command_observer.h"
#include "port_toggles.h"
#include "same_files.h"
#include "selection_watch.h"
#include "vkeys.h"
#include <DDSTextureLoader.h>
#include "../core/log.h"
#include "../core/fold_case.h"

#include <algorithm>
#include <atomic>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace PortApi {

static std::unordered_map<const CustomResource*, unsigned>
    g_deferred_pending; // under the engine lock: -> the load it was deferred in
static std::atomic<bool (*)(const DeferredTexture&, void*)> g_defer_sink{ nullptr };
static std::atomic<void*> g_defer_user{ nullptr };

// theirs: CustomResource::GetDDSFlags.
static unsigned DdsFlags(CustomColorSpace space)
{
    return space == CustomColorSpace::DEFAULT ? DirectX::DDS_LOADER_DEFAULT : (DirectX::DDS_LOADER_FLAGS)space;
}

void ForEachVariable(void (*cb)(const wchar_t* fq_name, float value, bool persist, void* user), void* user)
{
    std::lock_guard<std::recursive_mutex> engine_lk(EngineLock());
    if (!g_loaded || !cb) return;
    for (auto& kv : command_list_globals) {
        const CommandListVariable& v = kv.second;
        const bool persist = !!(v.flags & VariableFlags::PERSIST);
        cb(v.name.c_str(), v.fval, persist, user);
    }
}

void ForEachVariableSlot(void (*cb)(const wchar_t* fq_name, const float* slot, void* user), void* user)
{
    std::lock_guard<std::recursive_mutex> engine_lk(EngineLock());
    if (!g_loaded || !cb) return;
    for (auto& kv : command_list_globals) cb(kv.second.name.c_str(), &kv.second.fval, user);
}

void EngineValues::Take()
{
    vars.clear();
    vars.reserve(command_list_globals.size());
    for (const auto& kv : command_list_globals) vars.push_back(kv.second.fval);
    params = G->iniParams;
    shader_runs.clear();
    shader_runs.reserve(customShaders.size());
    for (const auto& kv : customShaders) shader_runs.emplace_back(kv.second.frame_no, kv.second.executions_this_frame);
}

void EngineValues::PutBack() const
{
    size_t i = 0;
    for (auto& kv : command_list_globals) {
        if (i == vars.size()) break;
        kv.second.fval = vars[i++];
    }
    // A redraw temporarily replays the step's inputs and then restores the live values. Both
    // changes must reach t120 even if the command list does not assign any IniParams itself.
    if (G->iniParams.size() != params.size() ||
        (!params.empty() && memcmp(G->iniParams.data(), params.data(), params.size() * sizeof(DirectX::XMFLOAT4)))) {
        G->iniParams = params;
        UploadIniParams();
    }
    size_t s = 0;
    for (auto& kv : customShaders) {
        if (s == shader_runs.size()) break;
        kv.second.frame_no = shader_runs[s].first;
        kv.second.executions_this_frame = shader_runs[s++].second;
    }
}

static std::wstring VarKey(const wchar_t* fq_name)
{
    std::wstring k = fq_name;
    for (auto& ch : k) {
        if (ch == L'/') ch = L'\\';
        ch = LowerCase(ch);
    }
    if (!k.empty() && k[0] == L'$') return k;
    if (!k.empty() && k[0] != L'\\') k.insert(k.begin(), L'\\');
    return L"$" + k;
}

// ns + name -> their fully-qualified key. The separator lives here, once, instead of at 15 call sites.
static std::wstring JoinNs(const wchar_t* ns, const wchar_t* name)
{
    std::wstring s = ns ? ns : L"";
    if (!s.empty() && s.back() != L'\\') s += L'\\';
    return s + (name ? name : L"");
}

float GetVarNs(const wchar_t* ns, const wchar_t* name, float def)
{
    return GetVar(JoinNs(ns, name).c_str(), def);
}

bool SetVarNs(const wchar_t* ns, const wchar_t* name, float value)
{
    return SetVar(JoinNs(ns, name).c_str(), value);
}

float GetVar(const wchar_t* fq_name, float def)
{
    if (!g_loaded || !fq_name) return def;
    std::lock_guard<std::recursive_mutex> engine_lk(EngineLock());
    auto it = command_list_globals.find(VarKey(fq_name));
    return (it == command_list_globals.end()) ? def : it->second.fval;
}

bool SetVar(const wchar_t* fq_name, float value)
{
    if (!g_loaded || !fq_name) return false;
    std::lock_guard<std::recursive_mutex> engine_lk(EngineLock());
    auto it = command_list_globals.find(VarKey(fq_name));
    if (it == command_list_globals.end()) return false;
    if (memcmp(&it->second.fval, &value, sizeof value) != 0 &&
        MigotoPort::g_selection_watch.VarWatched(&it->second.fval))
        MigotoPort::g_selection_watch.BumpInputs();
    it->second.fval = value;
    return true;
}

float* VarSlotNs(const wchar_t* ns, const wchar_t* name)
{
    if (!g_loaded) return nullptr;
    std::lock_guard<std::recursive_mutex> engine_lk(EngineLock());
    auto it = command_list_globals.find(VarKey(JoinNs(ns, name).c_str()));
    return it == command_list_globals.end() ? nullptr : &it->second.fval;
}

bool HideUiUidEnabled()
{
    std::lock_guard<std::recursive_mutex> lk(EngineLock());
    if (!g_loaded) return false;
    if (!G->fix_enabled) return false; // the Mods are hidden
    static unsigned generation = ~0u;
    static std::vector<const float*> flags;
    if (generation != g_generation) {
        generation = g_generation;
        flags.clear();
        const auto ns = PortHideUiNamespace();
        if (!ns.empty()) {
            flags.push_back(VarSlotNs(L"WWMIv1", L"enable_mods"));
            for (const auto* name : { L"uid", L"menu", L"friend", L"right", L"wright", L"time" })
                flags.push_back(VarSlotNs(ns.c_str(), name));
        }
    }
    for (const auto* value : flags)
        if (!value || *value != 1.f) return false;
    return !flags.empty();
}

void NoteCharacterMenu()
{
    std::lock_guard<std::recursive_mutex> lk(EngineLock());
    if (!g_loaded) return;
    static unsigned generation = ~0u;
    static std::vector<float*> flags;
    if (generation != g_generation) {
        generation = g_generation;
        flags.clear();
        if (auto* menu = VarSlotNs(L"WWMIv1", L"in_character_menu")) flags.push_back(menu);
        for (const auto& ns : PortMenuPreviewObservers())
            if (auto* flag = VarSlotNs(ns.c_str(), L"scale_preview_ui_seen")) flags.push_back(flag);
    }
    for (float* flag : flags) SetVarSlot(flag, generation, 1.f);
}

void SetVarSlot(float* slot, unsigned gen, float value)
{
    if (!g_loaded || !slot) return;
    std::lock_guard<std::recursive_mutex> engine_lk(EngineLock());
    if (gen != g_generation) return;
    if (memcmp(slot, &value, sizeof value) != 0 && MigotoPort::g_selection_watch.VarWatched(slot))
        MigotoPort::g_selection_watch.BumpInputs();
    *slot = value;
}

bool VarSlotHolds(const float* slot, unsigned gen, float value)
{
    const volatile unsigned& live_gen = g_generation;
    if (!slot || gen != live_gen) return false;
    const float held = *static_cast<const volatile float*>(slot);
    return gen == live_gen && memcmp(&held, &value, sizeof value) == 0;
}

float VarSlotOr(const float* slot, unsigned gen, const wchar_t* ns, const wchar_t* name, float def)
{
    if (!g_loaded) return def;
    std::lock_guard<std::recursive_mutex> engine_lk(EngineLock());
    if (gen == g_generation) return slot ? *slot : def;
    return GetVarNs(ns, name, def);
}

ID3D12Resource* FindCustomResource(const wchar_t* fq_name)
{
    std::lock_guard<std::recursive_mutex> engine_lk(EngineLock());
    if (!g_loaded || !fq_name) return nullptr;
    auto it = customResources.find(fq_name);
    if (it == customResources.end()) return nullptr;

    DeferTexture(&it->second);
    it->second.Substantiate(g_dev.GetPassThroughOrigDevice1(), (D3D11_BIND_FLAG)0, (D3D11_RESOURCE_MISC_FLAG)0);
    MigotoPort::WrapResource* wr = MigotoPort::AsWrapResource(it->second.resource);
    return wr ? wr->dx12 : nullptr;
}

ID3D12Resource* CustomResourceDx12(const void* custom)
{
    std::lock_guard<std::recursive_mutex> engine_lk(EngineLock());
    if (!g_loaded || !custom) return nullptr;
    CustomResource* r = const_cast<CustomResource*>(static_cast<const CustomResource*>(custom));
    r->Substantiate(g_dev.GetPassThroughOrigDevice1(), (D3D11_BIND_FLAG)0, (D3D11_RESOURCE_MISC_FLAG)0);
    MigotoPort::WrapResource* wr = MigotoPort::AsWrapResource(r->resource);
    return wr ? wr->dx12 : nullptr;
}

bool GetBufferResource(const wchar_t* fq_name, BufferResourceInfo* out)
{
    if (!out) return false;
    *out = BufferResourceInfo{};

    std::lock_guard<std::recursive_mutex> engine_lk(EngineLock());
    if (!g_loaded || !fq_name) return false;
    auto it = customResources.find(fq_name);
    if (it == customResources.end()) return false;

    {
        const CustomResourceType t = it->second.override_type;
        const bool declared_buffer = (t == CustomResourceType::BUFFER || t == CustomResourceType::STRUCTURED_BUFFER ||
            t == CustomResourceType::RAW_BUFFER);
        bool buf_file = false;
        const std::wstring& fn = it->second.filename;
        if (fn.size() >= 4 && _wcsicmp(fn.c_str() + fn.size() - 4, L".buf") == 0) buf_file = true;

        if (!it->second.substantiated && !declared_buffer && !buf_file) return false;

        if (!it->second.substantiated)
            it->second.Substantiate(g_dev.GetPassThroughOrigDevice1(), (D3D11_BIND_FLAG)0, (D3D11_RESOURCE_MISC_FLAG)0);
    }

    MigotoPort::WrapResource* wr = MigotoPort::AsWrapResource(it->second.resource);
    if (!wr || !wr->dx12) return false;
    if (wr->dim != D3D11_RESOURCE_DIMENSION_BUFFER) return false; // textures go through the SRV walk

    out->dx12 = wr->dx12;
    out->gpu_va = (unsigned long long)wr->dx12->GetGPUVirtualAddress() + wr->WindowOffset();

    if (auto* wb = static_cast<MigotoPort::WrapBuffer*>(wr)) {
        out->byte_width = wb->desc.ByteWidth;
        out->stride = wb->desc.StructureByteStride;
    }
    if (it->second.stride) out->stride = it->second.stride;
    if (!out->byte_width && it->second.buf_size) out->byte_width = it->second.buf_size;
    return true;
}

size_t BufferInitialData(const wchar_t* fq_name, void* out, size_t cap)
{
    std::lock_guard<std::recursive_mutex> engine_lk(EngineLock());
    if (!g_loaded || !fq_name || !out) return 0;
    auto it = customResources.find(fq_name);
    if (it == customResources.end() || !it->second.initial_data) return 0;
    const size_t n = (std::min)(cap, it->second.initial_data_size);
    memcpy(out, it->second.initial_data, n);
    return n;
}

bool SetBufferText(const wchar_t* fq_name, const char* text)
{
    std::lock_guard<std::recursive_mutex> engine_lk(EngineLock());
    if (!g_loaded || !fq_name || !text || !*text) return false;
    const auto it = customResources.find(fq_name);
    if (it == customResources.end()) return false;
    CustomResource& r = it->second;
    if (r.override_type != CustomResourceType::BUFFER || r.written_by_command_list || r.pool || r.pool_index != -2)
        return false;
    const size_t n = strlen(text);
    void* const copy = malloc(n);
    if (!copy) return false;
    memcpy(copy, text, n);
    free(r.initial_data);
    r.initial_data = copy;
    r.initial_data_size = n;
    r.filename.clear();
    r.override_format = DXGI_FORMAT_R8_UINT;
    r.override_byte_width = -1;
    r.override_stride = -1;
    r.override_array = (int)n;
    if (r.resource) r.resource->Release();
    if (r.view) r.view->Release();
    r.resource = nullptr;
    r.view = nullptr;
    r.is_null = true;
    r.substantiated = false;
    return true;
}

int KeyOf(const wchar_t* name)
{
    return ParseVKey(name);
}

float EngineTime()
{
    std::lock_guard<std::recursive_mutex> engine_lk(EngineLock());
    return G->gTime;
}

void* AcquireBufferObject(const wchar_t* fq_name)
{
    std::lock_guard<std::recursive_mutex> engine_lk(EngineLock());
    BufferResourceInfo bi;
    if (!GetBufferResource(fq_name, &bi)) return nullptr; // substantiates only a buffer, as above
    auto it = customResources.find(fq_name);
    if (it == customResources.end() || !it->second.resource) return nullptr;
    it->second.resource->AddRef();
    return it->second.resource;
}

void SetTextureDeferral(bool (*sink)(const DeferredTexture& t, void* user), void* user)
{
    if (sink) g_defer_user.store(user, std::memory_order_release);
    g_defer_sink.store(sink, std::memory_order_release);
}

void DeferTexture(CustomResource* r)
{
    const auto sink = g_defer_sink.load(std::memory_order_acquire);
    if (!sink || !r || r->substantiated || r->resource || r->view) return;
    const std::wstring& fn = r->filename;
    if (fn.size() < 4 || _wcsicmp(fn.c_str() + fn.size() - 4, L".dds") != 0) return;
    std::lock_guard<std::recursive_mutex> engine_lk(EngineLock());
    if (!g_loaded || r->substantiated || r->resource || r->view) return;
    const auto& names = CustomResourceNameIndex();
    const auto n = names.find(r);
    if (n == names.end()) return;
    D3D11_BIND_FLAG bind =
        (D3D11_BIND_FLAG)(r->bind_flags | D3D11_BIND_SHADER_RESOURCE); // the flag its assignment would add
    if (r->override_bind_flags != CustomResourceBindFlags::INVALID) bind = (D3D11_BIND_FLAG)r->override_bind_flags;
    D3D11_RESOURCE_MISC_FLAG misc = r->misc_flags;
    if (r->override_misc_flags != ResourceMiscFlags::INVALID) misc = (D3D11_RESOURCE_MISC_FLAG)r->override_misc_flags;
    DeferredTexture t{ *n->second, fn, (unsigned)bind, (unsigned)misc, DdsFlags(r->override_color_space) };
    t.share = MayShareTexture(*r, t.bind_flags, t.misc_flags);
    const bool here = t.share && TakeSharedTexture(r);
    if (!here) {
        if (const SharedTexture* const with = SharedTextureOf(r)) t.shared_as = *names.at(with->sections.front());
        if (!sink(t, g_defer_user.load(std::memory_order_acquire))) return;
        g_deferred_pending[r] = g_generation;
    }
    r->substantiated = true; // Substantiate's first act, so the draw loads nothing itself
    r->bind_flags = bind;
    r->misc_flags = misc;
}

bool DeferredPending(CustomResource* r)
{
    std::lock_guard<std::recursive_mutex> engine_lk(EngineLock());
    return r && g_deferred_pending.count(r) != 0;
}

ID3D12Resource* LoadedSelection(const void* custom, unsigned gen, bool* gone)
{
    if (gone) *gone = true;
    if (!custom) return nullptr;
    std::lock_guard<std::recursive_mutex> engine_lk(EngineLock());
    if (!g_loaded || gen != g_generation) return nullptr;
    CustomResource* r = const_cast<CustomResource*>(static_cast<const CustomResource*>(custom));
    if (!r->resource) {
        if (gone) *gone = g_deferred_pending.count(r) == 0;
        return nullptr;
    }
    MigotoPort::WrapResource* wr = MigotoPort::AsWrapResource(r->resource);
    if (!wr || !wr->dx12) return nullptr;
    if (gone) *gone = false;
    return wr->dx12;
}

void LoadDeferredNow(CustomResource* r)
{
    if (!r || r->resource || r->view) return;
    std::lock_guard<std::recursive_mutex> engine_lk(EngineLock());
    auto it = g_deferred_pending.find(r);
    if (it == g_deferred_pending.end()) return;
    const bool this_load = it->second == g_generation;
    g_deferred_pending.erase(it);
    if (!g_loaded || !this_load || r->resource || r->view) return;
    // Not one that is shared, which may have been made smaller.
    ID3D11Resource* res = LoadDeferredTexture({ std::wstring(), r->filename, (unsigned)r->bind_flags,
        (unsigned)r->misc_flags, DdsFlags(r->override_color_space) });
    if (!res) return;
    r->resource = res;
    r->device = g_dev.GetPassThroughOrigDevice1();
    r->is_null = false;
    MigotoPort::g_selection_watch.BumpInputs();
    const auto& names = CustomResourceNameIndex();
    const auto n = names.find(r);
    logger::write(
        "TEXDEFER-NOW %ls: a copy or a compute bind read it before the background load had -- loaded now, as on DX11",
        n != names.end() ? n->second->c_str() : r->filename.c_str());
}

static HRESULT CreateDds(const DeferredTexture& t, const MigotoPort::FileBytes& file, size_t maxsize, ID3D11Resource** res)
{
    ID3D11Device* const dev = g_dev.GetPassThroughOrigDevice1();
    const auto flags = (DirectX::DDS_LOADER_FLAGS)t.dds_flags;
    return file.data ? DirectX::CreateDDSTextureFromMemoryEx(dev, file.data.get(), file.size, maxsize,
                           D3D11_USAGE_DEFAULT, t.bind_flags, 0, t.misc_flags, flags, res, nullptr, nullptr)
                     : DirectX::CreateDDSTextureFromFileEx(dev, t.filename.c_str(), maxsize, D3D11_USAGE_DEFAULT,
                           t.bind_flags, 0, t.misc_flags, flags, res, nullptr, nullptr);
}

static ID3D11Resource* LoadDds(const DeferredTexture& t, const MigotoPort::FileBytes& file) // empty: not read yet
{
    EnsureCOM();
    ID3D11Resource* res = nullptr;
    HRESULT hr = CreateDds(t, file, t.maxsize, &res);
    if (FAILED(hr) && t.maxsize) {
        logger::write("PORT: %ls did not load at %u px or less (0x%08x) -- loaded in full", t.filename.c_str(),
            t.maxsize, (unsigned)hr);
        hr = CreateDds(t, file, 0, &res);
    }
    if (FAILED(hr))
        logger::write("PORT: failed to load custom texture resource %ls: 0x%08x", t.filename.c_str(), (unsigned)hr);
    return SUCCEEDED(hr) ? res : nullptr;
}

ID3D11Resource* LoadDeferredTexture(const DeferredTexture& t)
{
    return LoadDds(t, {});
}

bool TextureFileUnchanged(const DeferredTexture& t)
{
    return !t.content || MigotoPort::g_same_files.Known(t.filename) == t.content;
}

// The [Resource] the background thread brings a texture for, if it has none yet; under the engine lock. One of a later
// load may have the name and another file, and asks for itself.
static CustomResource* WaitingForTexture(const DeferredTexture& t, unsigned gen)
{
    const auto it = g_loaded && gen == g_generation ? customResources.find(t.fq_name) : customResources.end();
    return it == customResources.end() || it->second.resource || it->second.view ? nullptr : &it->second;
}

static bool ShareTexture(const DeferredTexture& t, unsigned gen, unsigned content)
{
    std::lock_guard<std::recursive_mutex> engine_lk(EngineLock());
    CustomResource* const r = WaitingForTexture(t, gen);
    if (!r || !MayShareTexture(*r, t.bind_flags, t.misc_flags)) return false;
    JoinSharedTexture(r, t, content);
    if (!TakeSharedTexture(r)) return false;
    g_deferred_pending.erase(r);
    return true;
}

static bool PublishTexture(const DeferredTexture& t, unsigned gen, unsigned content, ID3D11Resource* res)
{
    std::lock_guard<std::recursive_mutex> engine_lk(EngineLock());
    CustomResource* const r = WaitingForTexture(t, gen);
    if (!r) return false;
    if (content && MayShareTexture(*r, t.bind_flags, t.misc_flags)) {
        SharedTexture* const with = JoinSharedTexture(r, t, content);
        if (!with->texture) with->texture = res;
    }
    r->resource = res;
    r->device = g_dev.GetPassThroughOrigDevice1();
    r->is_null = false; // LoadFromFile's outcome
    g_deferred_pending.erase(r);
    MigotoPort::g_selection_watch.BumpInputs();
    return true;
}

static void TextureFailed(const DeferredTexture& t, unsigned gen)
{
    std::lock_guard<std::recursive_mutex> engine_lk(EngineLock());
    CustomResource* const r = WaitingForTexture(t, gen);
    if (!r) return;
    auto pending = g_deferred_pending.find(r);
    if (pending == g_deferred_pending.end() || pending->second != gen) return;
    g_deferred_pending.erase(pending);
    MigotoPort::g_selection_watch.BumpInputs();
}

BroughtIn BringInTexture(const DeferredTexture& t, unsigned gen, long long* locked)
{
    const auto timed = [locked](auto&& on_the_lock) {
        LARGE_INTEGER a;
        LARGE_INTEGER b;
        QueryPerformanceCounter(&a);
        const bool done = on_the_lock();
        QueryPerformanceCounter(&b);
        *locked += b.QuadPart - a.QuadPart;
        return done;
    };
    unsigned content = 0;
    MigotoPort::FileBytes file;
    if (t.share) {
        const unsigned known = MigotoPort::g_same_files.Known(t.filename);
        if (known && timed([&] { return ShareTexture(t, gen, known); })) return BroughtIn::Shared;
        file = MigotoPort::ReadWholeFile(t.filename);
        if (file.data) content = MigotoPort::g_same_files.ContentOf(t.filename, file);
        if (content && content != known && timed([&] { return ShareTexture(t, gen, content); })) return BroughtIn::Shared;
    }
    ID3D11Resource* const res = LoadDds(t, file);
    file.data.reset();
    if (res && timed([&] { return PublishTexture(t, gen, content, res); })) return BroughtIn::Loaded;
    if (res)
        res->Release();
    else
        timed([&] {
            TextureFailed(t, gen);
            return true;
        });
    return BroughtIn::No;
}

// This ini load's .dds [Resource]s, under the engine lock.
static const std::vector<std::pair<const std::wstring*, CustomResource*>>& DdsResources()
{
    static std::vector<std::pair<const std::wstring*, CustomResource*>> s_list;
    static unsigned s_gen = ~0u;
    if (s_gen != g_generation) {
        s_gen = g_generation;
        s_list.clear();
        for (auto& kv : customResources) {
            const std::wstring& fn = kv.second.filename;
            if (fn.size() >= 4 && _wcsicmp(fn.c_str() + fn.size() - 4, L".dds") == 0 &&
                _wcsnicmp(kv.first.c_str(), L"resource\\", 9) == 0)
                s_list.push_back({ &kv.first, &kv.second });
        }
    }
    return s_list;
}

static void LoadedTexturesWithPrefix(const std::wstring& prefix, std::vector<LoadedTexture>& out)
{
    std::lock_guard<std::recursive_mutex> engine_lk(EngineLock());
    if (!g_loaded) return;
    std::unordered_set<const SharedTexture*> told;
    const auto& names = CustomResourceNameIndex();
    for (const auto& [fq, rp] : DdsResources()) {
        CustomResource& r = *rp;
        if (!r.resource || _wcsnicmp(fq->c_str(), prefix.c_str(), prefix.size()) != 0) continue;
        MigotoPort::WrapResource* wr = MigotoPort::AsWrapResource(r.resource);
        if (!wr || !wr->dx12 || wr->dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D) continue;
        const SharedTexture* const with = SharedTextureOf(&r);
        if (with && !told.insert(with).second) continue;
        LoadedTexture t{ { *fq, r.filename, (unsigned)r.bind_flags, (unsigned)r.misc_flags,
                             DdsFlags(r.override_color_space) },
            r.resource, wr->dx12, { NamespaceOfResource(*fq) } };
        if (with && with->sections.size() > 1) {
            t.load.fq_name = *names.at(with->sections.front());
            t.load.content = with->content;
            for (const CustomResource* const s : with->sections) {
                if (!s->resource) continue;
                std::wstring ns = NamespaceOfResource(*names.at(s));
                if (std::ranges::find(t.namespaces, ns) == t.namespaces.end()) t.namespaces.push_back(std::move(ns));
            }
        }
        r.resource->AddRef();
        out.push_back(std::move(t));
    }
}

void LoadedTexturesOf(const wchar_t* ns, std::vector<LoadedTexture>& out)
{
    if (!ns || !*ns) return;
    LoadedTexturesWithPrefix(std::wstring(L"resource\\") + ns + L"\\", out);
}

void LoadedTexturesAll(std::vector<LoadedTexture>& out)
{
    LoadedTexturesWithPrefix(L"resource\\", out);
}

ID3D11Resource* CreateEmptyTexture(const DeferredTexture& like, unsigned width, unsigned height, DXGI_FORMAT format)
{
    D3D11_TEXTURE2D_DESC d{};
    d.Width = width;
    d.Height = height;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = like.bind_flags | D3D11_BIND_SHADER_RESOURCE;
    d.MiscFlags = like.misc_flags & ~(D3D11_RESOURCE_MISC_TEXTURECUBE | D3D11_RESOURCE_MISC_GENERATE_MIPS);
    ID3D11Texture2D* tex = nullptr;
    const HRESULT hr = g_dev.GetPassThroughOrigDevice1()->CreateTexture2D(&d, nullptr, &tex);
    if (FAILED(hr)) {
        logger::write("PORT: no %ux%u texture for a smaller copy of %ls: 0x%08x", width, height, like.filename.c_str(),
            (unsigned)hr);
        return nullptr;
    }
    return tex;
}

// Where the section of this name, and those that share with it, hold `was`, they hold `now` from here on. Null: nothing,
// as before their first load.
static bool ReplaceTexture(const wchar_t* fq_name, ID3D11Resource* was, ID3D11Resource* now)
{
    const auto it = customResources.find(fq_name);
    if (it == customResources.end()) return false;
    SharedTexture* const with = SharedTextureOf(&it->second);
    const std::vector<CustomResource*> alone{ &it->second };
    bool replaced = false;
    for (CustomResource* const r : with ? with->sections : alone) {
        if (r->resource != was) continue;
        if (now && replaced) now->AddRef();
        r->resource = now;
        was->Release();
        if (r->view) {
            r->view->Release();
            r->view = nullptr;
        }
        r->is_null = !now;
        if (!now) {
            r->substantiated = false;
            g_deferred_pending.erase(r);
        }
        replaced = true;
    }
    if (!replaced) return false;
    if (with) with->texture = now;
    MigotoPort::g_selection_watch.BumpInputs();
    return true;
}

bool SwapTextureResource(const wchar_t* fq_name, ID3D11Resource* was, ID3D11Resource* fresh)
{
    std::lock_guard<std::recursive_mutex> engine_lk(EngineLock());
    return g_loaded && fq_name && was && fresh && ReplaceTexture(fq_name, was, fresh);
}

void ReleaseOldTextures(const std::unordered_map<ID3D11Resource*, ID3D11Resource*>& old_to_new)
{
    std::lock_guard<std::recursive_mutex> engine_lk(EngineLock());
    if (!g_loaded || old_to_new.empty()) return;
    for (auto& kv : customResources) {
        CustomResource& r = kv.second;
        const auto it = r.resource ? old_to_new.find(r.resource) : old_to_new.end();
        if (it == old_to_new.end() || !it->second) continue;
        it->second->AddRef();
        r.resource->Release();
        r.resource = it->second;
        if (r.view) {
            r.view->Release();
            r.view = nullptr;
        }
    }
    for (ResourceCopyOperation* op : MigotoPort::g_command_observer.Copies()) {
        if (!op->cached_view) continue;
        ID3D11Resource* res = nullptr;
        op->cached_view->GetResource(&res);
        if (!res) continue;
        const bool old = old_to_new.count(res) != 0;
        res->Release();
        if (!old) continue;
        op->cached_view->Release();
        op->cached_view = nullptr;
    }
    // Their register of files keeps what it loaded for the next load, which would leave all of it on the card.
    std::unordered_set<ID3D11Resource*> was;
    for (const auto& [res, now] : old_to_new) was.insert(res);
    ReleaseUnusedFileResources(was);
}

std::unordered_set<ID3D11Resource*> HeldByRef(const std::vector<std::pair<std::wstring, ID3D11Resource*>>& textures)
{
    std::unordered_set<ID3D11Resource*> held;
    std::lock_guard<std::recursive_mutex> engine_lk(EngineLock());
    if (!g_loaded || textures.empty()) return held;
    std::unordered_map<ID3D11Resource*, const CustomResource*> own_of;
    for (const auto& [fq, res] : textures) {
        const auto it = customResources.find(fq);
        if (it != customResources.end()) own_of[res] = &it->second;
    }
    for (const auto& kv : customResources) {
        const auto it = kv.second.resource ? own_of.find(kv.second.resource) : own_of.end();
        if (it == own_of.end() || it->second == &kv.second) continue;
        const SharedTexture* const with = SharedTextureOf(it->second);
        if (!with || with != SharedTextureOf(&kv.second)) held.insert(it->first);
    }
    return held;
}

bool EvictTexture(const wchar_t* fq_name, ID3D11Resource* was)
{
    std::lock_guard<std::recursive_mutex> engine_lk(EngineLock());
    return g_loaded && fq_name && was && ReplaceTexture(fq_name, was, nullptr);
}

size_t EvictBuffers(const std::vector<std::wstring>& fq_names)
{
    std::lock_guard<std::recursive_mutex> engine_lk(EngineLock());
    if (!g_loaded) return 0;
    std::unordered_map<ID3D11Resource*, ID3D11Resource*> old_to_none;
    for (const std::wstring& fq : fq_names) {
        const auto it = customResources.find(fq);
        if (it == customResources.end()) continue;
        CustomResource& r = it->second;
        // One a list writes into, or a pool deals out, holds more than its file.
        if (!r.resource || !r.substantiated || r.filename.empty() || r.written_by_command_list || r.pool ||
            r.pool_index != -2)
            continue;
        const MigotoPort::WrapResource* const wr = MigotoPort::AsWrapResource(r.resource);
        if (!wr || wr->dim != D3D11_RESOURCE_DIMENSION_BUFFER) continue;
        old_to_none.emplace(r.resource, nullptr);
        r.resource->Release();
        r.resource = nullptr;
        if (r.view) {
            r.view->Release();
            r.view = nullptr;
        }
        r.is_null = true;
        r.substantiated = false;
    }
    ReleaseOldTextures(old_to_none);
    return old_to_none.size();
}

void ForEachCustomResource(void (*cb)(const wchar_t*, const wchar_t*, int, bool, ID3D12Resource*, void*), void* user,
    bool (*want)(ID3D12Resource*, void*), unsigned part, unsigned parts)
{
    if (!g_loaded || !cb) return;
    std::lock_guard<std::recursive_mutex> engine_lk(EngineLock());
    const auto tell = [&](auto& kv) {
        MigotoPort::WrapResource* wr = MigotoPort::AsWrapResource(kv.second.resource);
        ID3D12Resource* dx12 = wr ? wr->dx12 : nullptr;
        if (want && !want(dx12, user)) return;
        cb(kv.first.c_str(), kv.second.filename.c_str(), (int)kv.second.override_type, kv.second.substantiated, dx12,
            user);
    };
    if (parts <= 1) {
        for (auto& kv : customResources) tell(kv);
        return;
    }
    const size_t buckets = customResources.bucket_count();
    for (size_t b = buckets * part / parts, last = buckets * (part + 1) / parts; b < last; ++b)
        for (auto it = customResources.begin(b), end = customResources.end(b); it != end; ++it) tell(*it);
}
} // namespace PortApi
