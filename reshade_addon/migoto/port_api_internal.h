#pragma once
#include "port_api.h"
#include "../core/engine_mutex.h"
#include <DirectXMath.h>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <cstdint>

class HackerDevice;
struct TextureOverride;
class ExplicitCommandListSection;
class CustomResource;

namespace PortApi {

// The one device/context pair their engine runs against, and whether a config is loaded (port_api.cpp).
extern HackerDevice g_dev;
extern FrameAnalysisContext g_ctx;
extern bool g_loaded;
extern unsigned g_generation; // bumped on every (re)load

// Their engine assumes the immediate context's single thread; every call in holds this.
EngineMutex& EngineLock();

// InitIniParams is called on our [Present] command list, including from inside their ReloadConfig.
void RunConstants();
void UploadIniParams();

// Parse-time snapshots and indexes (port_parse_index.cpp). Rebuilt after every parse, read lock-free.
void RebuildParseSnapshots();
bool OverrideHashKnown(uint64_t h);
bool TextureOverrideHashKnown(uint32_t h); // true before the first parse: unknown, ask the engine
// By names and addresses that stay until the next parse.
std::unordered_map<std::wstring_view, TextureOverride*>& SectionIndex();
bool TextureOverrideAssignsThis(TextureOverride* to);
void TextureOverrideReadVars(TextureOverride* to, std::vector<const float*>& vars);
std::unordered_map<std::wstring_view, ExplicitCommandListSection*>& ExplicitIndex();
std::unordered_map<const void*, const std::wstring*>& ExplicitNameIndex();
std::unordered_map<const void*, const std::wstring*>& CustomResourceNameIndex();

// The [TextureOverride] sections of a namespace.
void ForEachSectionOfNs(const wchar_t* ns, const std::function<void(const TextureOverride&)>& tell);

// Each extra copy drawn this frame gets its mod's [CommandListUpdateMergedSkeleton] run on its own state (port_skel_copies.cpp).
void RunSkelCopyUpdates();

// A .dds the background loader has not published yet, loaded now: a copy or a compute bind is about to read it
// (port_vars.cpp).
void LoadDeferredNow(CustomResource* r);
// ... and one a draw's slot is about to ask for, offered to the deferral sink if not loaded yet (port_vars.cpp).
void DeferTexture(CustomResource* r);
// ... and whether the background loader still has it.
bool DeferredPending(CustomResource* r);

// One texture for several [Resource] sections, as their files are the same (port_shared_textures.cpp). All under the
// engine lock.
struct SharedTexture {
    unsigned content = 0; // MigotoPort::SameFiles' number for it
    ID3D11Resource* texture = nullptr; // what those of them that have one hold, no reference; null while none has
    std::vector<CustomResource*> sections; // the first one's name is the texture's
    ID3D11Resource* made = nullptr; // what TextureMade was told of, no reference; of no meaning unless it is `texture`
};
bool HoldsItsFile(const CustomResource& r, unsigned bind, unsigned misc); // ... alone, for shaders to read
bool MayShareTexture(const CustomResource& r, unsigned bind, unsigned misc);
SharedTexture* SharedTextureOf(const CustomResource* r); // null: it is on its own
// From now on r is one of the sections with this content that load it as `t` says.
SharedTexture* JoinSharedTexture(CustomResource* r, const DeferredTexture& t, unsigned content);
bool TakeSharedTexture(CustomResource* r); // r, which has no texture, holds what the others hold; false: they have none
void KeepMadeTextures(); // right before the inis are read again

// [Filter] matching (port_publish.cpp): this thread's game draw, and the add-on's dHash of a game texture's mip.
unsigned CallNumber();
bool TextureDHash(ID3D12Resource* res, unsigned mip, unsigned view_format, uint64_t* out);
// After a parse of the mod tree, under the engine lock: whether it loaded a [Filter].
void FiltersParsed();
// After a parse of the mod tree, under the engine lock: the [ShaderRegex*] groups, copied for ShaderRegexSelect.
void ShaderRegexParsed();
// The text a [ShaderRegex*] pattern was compiled from (port_globals.cpp), for as long as its code lives.
bool ShaderRegexPatternText(const void* code, std::string* out);

// Every variable's value, the ini params and each custom shader's runs this frame, put back after a run that is to
// leave none of its writes (port_vars.cpp). Caller holds the engine lock across both.
struct EngineValues {
    std::vector<float> vars;
    std::vector<DirectX::XMFLOAT4> params;
    std::vector<std::pair<unsigned, int>> shader_runs; // frame_no, executions_this_frame
    void Take();
    void PutBack() const;
};

} // namespace PortApi
