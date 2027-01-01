#include "port_compat.h"
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

#undef D3DCompile
extern "C" HRESULT WINAPI D3DCompile(LPCVOID source, SIZE_T bytes, LPCSTR name, const D3D_SHADER_MACRO* defines,
    ID3DInclude* include, LPCSTR entry, LPCSTR target, UINT flags1, UINT flags2, ID3DBlob** code, ID3DBlob** errors);

namespace PortApi {
extern unsigned g_generation;
}

namespace MigotoPort {

namespace {
std::mutex& Mtx()
{
    static std::mutex* m = new std::mutex();
    return *m;
}
std::wstring& IniRootStore()
{
    static auto* s = new std::wstring();
    return *s;
}
} // namespace

void SetIniRoot(const wchar_t* dir)
{
    std::lock_guard<std::mutex> l(Mtx());
    if (!dir || !*dir) {
        IniRootStore().clear();
        return;
    }
    std::wstring d(dir);
    if (d.back() != L'\\' && d.back() != L'/') d += L'\\'; // their code appends the filename directly
    IniRootStore() = d;
}

const wchar_t* IniRoot()
{
    std::lock_guard<std::mutex> l(Mtx());
    return IniRootStore().empty() ? nullptr : IniRootStore().c_str();
}

void MigotoDir(wchar_t* out, unsigned long count)
{
    if (out && count) wcsncpy_s(out, count, MigotoDir().c_str(), _TRUNCATE);
}

std::wstring MigotoDir()
{
    if (const wchar_t* root = IniRoot()) return root;
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = PortRealGetModuleFileNameW(migoto_handle, path.data(), (DWORD)path.size());
        if (!n) return {};
        if (n < path.size()) {
            path.resize(n);
            break;
        }
        path.resize(path.size() * 2);
    }
    return path.substr(0, path.rfind(L'\\') + 1);
}

} // namespace MigotoPort

// The shaders of WWMI and of the Mods are HLSL, and their d3dx.ini says not to keep what they were compiled to on the
// disk. A reload compiled all of them again, milliseconds each, when hardly ever one of them changed. Under the engine
// lock, as everything that loads scripts.
extern "C" HRESULT WINAPI PortD3DCompile(LPCVOID source, SIZE_T bytes, LPCSTR name, const D3D_SHADER_MACRO* defines,
    ID3DInclude* include, LPCSTR entry, LPCSTR target, UINT flags1, UINT flags2, ID3DBlob** code, ID3DBlob** errors)
{
    struct Compiled {
        Microsoft::WRL::ComPtr<ID3DBlob> code;
        unsigned used = 0; // the load
    };
    static auto* const kept = new std::map<std::pair<uint64_t, uint64_t>, Compiled>; // by what went in
    static unsigned s_load = 0;
    const std::string_view text(static_cast<const char*>(source), bytes);
    const bool whole = code && text.find("#include") == text.npos; // what it includes may have changed
    std::pair<uint64_t, uint64_t> key;
    if (whole) {
        if (s_load != PortApi::g_generation) {
            s_load = PortApi::g_generation;
            std::erase_if(*kept, [](const auto& s) { return s_load - s.second.used > 2; }); // a reload counts for two
        }
        std::string all = std::to_string(flags1) + ' ' + std::to_string(flags2) + '\n';
        for (const char* const part : { name, entry, target }) (all += part ? part : "") += '\n';
        for (const D3D_SHADER_MACRO* d = defines; d && d->Name; ++d)
            ((all += d->Name) += '=') += std::string(d->Definition ? d->Definition : "") + '\n';
        all += text;
        key.first = std::hash<std::string>{}(all);
        for (const char c : all) key.second = ((key.second ^ (uint8_t)c) * 0x9e3779b97f4a7c15ull) ^ (key.second >> 29);
        if (const auto i = kept->find(key); i != kept->end()) {
            i->second.used = s_load;
            if (errors) *errors = nullptr;
            return i->second.code.CopyTo(code);
        }
    }
    Microsoft::WRL::ComPtr<ID3DBlob> told;
    const HRESULT hr = D3DCompile(source, bytes, name, defines, include, entry, target, flags1, flags2, code, &told);
    if (whole && SUCCEEDED(hr) && *code && !told) (*kept)[key] = { *code, s_load };
    if (errors) *errors = told.Detach();
    return hr;
}
