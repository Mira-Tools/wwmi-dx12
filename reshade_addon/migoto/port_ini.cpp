#include "CommandList.h"
#include "globals.h"
#include "input.h"
#include "port_ini.h"
#include "port_keygate.h"
#include "Mira/Match.h"

void PortOptimiseCommandLists(HackerDevice* device);
void PortRegisterKeyBinding(const wchar_t* section, LPCWSTR ini_key, const wchar_t* key_name,
    shared_ptr<InputListener> listener, int auto_repeat, int down_delay, int up_delay,
    InputDisableScope input_disable_scope = InputDisableScope::INVALID);

namespace Mira::Match {
void KeepAndHold();
}

// At the end of a reload their code lets go of the text of the scripts, right after it called Mira::Match::Keep(). The
// add-on reads that text when the reload is over: it is held meanwhile (PortSectionsRead).
#define Keep KeepAndHold
#define optimise_command_lists PortOptimiseCommandLists
#define RegisterKeyBinding(...) PortRegisterKeyBinding(id, __VA_ARGS__)

#include "IniHandler.cpp"

#undef Keep
#undef optimise_command_lists
#undef RegisterKeyBinding

namespace {
IniSections g_held;

// What is asked for while the game runs, when the text is gone.
struct Kept {
    struct PsFile {
        wstring folder; // of the script, below the engine's; empty: none of its own
        wstring file;
    };
    std::vector<std::pair<wstring, wstring>> files; // every script and its namespace
    std::unordered_map<const CustomShader*, PsFile> ps;
    std::unordered_set<wstring> read_pipeline; // [TextureOverride] sections with a condition on a shader
    std::vector<wstring> menu_observers;
    wstring hide_ui;
};
Kept g_kept;
bool g_text_gone = false;

// f(file, its namespace) for every script, once.
template <class F> void EachFile(F f)
{
    std::unordered_set<wstring, WStringInsensitiveHash, WStringInsensitiveEquality> seen;
    for (const auto& [name, s] : ini_sections) {
        const wstring& file = s.ini_path.empty() ? s.ini_namespace : s.ini_path;
        if (file.empty() || seen.contains(file)) continue;
        seen.insert(file);
        f(file, s.ini_namespace);
    }
}

// A line `if ps == ...` or `elif !(vs ...`, by the part of it that the parser took for a key.
bool AsksForShader(const wstring& key)
{
    std::wstring_view k(key);
    const auto skip = [&](const wchar_t* any) {
        const size_t at = k.find_first_not_of(any);
        k.remove_prefix(at == k.npos ? k.size() : at);
    };
    skip(L" ");
    if (k.size() > 3 && !_wcsnicmp(k.data(), L"if ", 3))
        k.remove_prefix(3);
    else if (k.size() > 5 && !_wcsnicmp(k.data(), L"elif ", 5))
        k.remove_prefix(5);
    else
        return false;
    skip(L" (!");
    if (k.size() < 2 || (k.size() > 2 && !wcschr(L" =<>", k[2]))) return false;
    return !_wcsnicmp(k.data(), L"cs", 2) || !_wcsnicmp(k.data(), L"vs", 2) || !_wcsnicmp(k.data(), L"ps", 2);
}

bool AsksForShader(const IniSection& s)
{
    return std::ranges::any_of(s.kv_vec, [](const IniLine& line) { return AsksForShader(line.first); });
}

std::vector<wstring> MenuPreviewObservers();
wstring HideUiNamespace();
} // namespace

void Mira::Match::KeepAndHold()
{
    Keep();
    g_held.swap(ini_sections);
}

void PortSectionsRead()
{
    if (g_held.empty()) return;
    ini_sections.swap(g_held);
    g_held.clear();
}

void PortReleaseSections()
{
    Kept kept;
    EachFile([&](const wstring& file, const wstring& ns) { kept.files.push_back({ file, ns }); });
    for (const auto& [name, s] : ini_sections)
        if (!_wcsnicmp(name.c_str(), L"TextureOverride", 15) && AsksForShader(s)) kept.read_pipeline.insert(name);
    for (const auto& [name, shader] : customShaders) {
        const wstring* const file = GetIniWstring(name.c_str(), L"ps");
        if (!file) continue;
        Kept::PsFile& ps = kept.ps[&shader];
        ps.file = *file;
        get_namespaced_section_path(name.c_str(), &ps.folder);
    }
    kept.menu_observers = MenuPreviewObservers();
    kept.hide_ui = HideUiNamespace();
    g_kept = std::move(kept);
    g_text_gone = true;
    ReleaseScriptSections();
}

void PortOptimiseCommandLists(HackerDevice* device)
{
    g_text_gone = false; // a load has just read it again
    MigotoPort::WrapObservedCommands(registered_command_lists);
    optimise_command_lists(device);
    MigotoPort::ObservedCommandsSealed();
}

void PortRegisterKeyBinding(const wchar_t* section, LPCWSTR ini_key, const wchar_t* key_name,
    shared_ptr<InputListener> listener, int auto_repeat, int down_delay, int up_delay,
    InputDisableScope input_disable_scope)
{
    if (listener && section && !wcscmp(ini_key, L"Key")) {
        wstring ns;
        get_section_namespace(section, &ns);
        listener = MigotoPort::GateKeyListener(listener, ns, section);
    }
    RegisterKeyBinding(ini_key, key_name, listener, auto_repeat, down_delay, up_delay, input_disable_scope);
}

bool PortSectionFolder(const wchar_t* section, wstring* ret)
{
    wstring rel;
    if (!get_namespaced_section_path(section, &rel))
        return false;
    *ret = MigotoPort::MigotoDir() + rel;
    while (!ret->empty() && (ret->back() == L'\\' || ret->back() == L'/'))
        ret->pop_back();
    return !ret->empty();
}

bool PortIniNamespace(const wchar_t* abs_ini_path, wstring* ret)
{
    wstring path(abs_ini_path);
    wstring root = MigotoPort::MigotoDir();
    for (auto& ch : path)
        if (ch == L'/') ch = L'\\';
    for (auto& ch : root)
        if (ch == L'/') ch = L'\\';
    if (root.empty() || path.size() <= root.size() ||
        _wcsnicmp(path.c_str(), root.c_str(), root.size()) != 0)
        return false;
    const wstring rel = path.substr(root.size());

    bool found = false;
    PortForEachIniFile([&](const wstring& file, const wstring& ns) {
        if (found || _wcsicmp(file.c_str(), rel.c_str()) != 0) return;
        found = true;
        *ret = ns;
    });
    return found && !ret->empty();
}

bool PortCustomShaderPsFile(const CustomShader* cs, wstring* ret)
{
    Kept::PsFile ps;
    if (g_text_gone) {
        const auto i = g_kept.ps.find(cs);
        if (i == g_kept.ps.end()) return false;
        ps = i->second;
    } else {
        const auto i = std::ranges::find_if(customShaders, [cs](const auto& kv) { return &kv.second == cs; });
        const wstring* const file = i == customShaders.end() ? nullptr : GetIniWstring(i->first.c_str(), L"ps");
        if (!file) return false;
        ps.file = *file;
        get_namespaced_section_path(i->first.c_str(), &ps.folder);
    }
    const wstring base = MigotoPort::MigotoDir();
    if (base.empty()) return false;
    if (!ps.folder.empty()) {
        *ret = base + ps.folder + ps.file;
        if (GetFileAttributes(ret->c_str()) != INVALID_FILE_ATTRIBUTES) return true;
    }
    *ret = base + ps.file;
    return true;
}

bool PortCustomPixelShaderFile(const void* ps, wstring* ret)
{
    for (const auto& kv : customShaders)
        if (ps && static_cast<const void*>(kv.second.ps) == ps) return PortCustomShaderPsFile(&kv.second, ret);
    return false;
}

void PortForEachIniFile(const std::function<void(const wstring& rel_path, const wstring& ns)>& cb)
{
    if (!g_text_gone) return EachFile(cb);
    for (const auto& [file, ns] : g_kept.files) cb(file, ns);
}

bool PortReadsPipelineState(const wstring& section)
{
    if (g_text_gone) return g_kept.read_pipeline.contains(section);
    const auto i = ini_sections.find(section);
    return i != ini_sections.end() && AsksForShader(i->second);
}

std::vector<std::wstring> PortMenuPreviewObservers()
{
    return g_text_gone ? g_kept.menu_observers : MenuPreviewObservers();
}

std::wstring PortHideUiNamespace()
{
    return g_text_gone ? g_kept.hide_ui : HideUiNamespace();
}

namespace {
// One of the DX11 preview shaders also has visibility commands on it. The DX12
// backdrop identifies the menu, not that specific draw, so never dispatch the hash.
std::vector<std::wstring> MenuPreviewObservers()
{
    std::vector<std::wstring> names;
    for (const auto& [section, ini] : ini_sections) {
        if (_wcsnicmp(section.c_str(), L"ShaderOverride", 14) || ini.ini_namespace.empty()) continue;
        bool hash = false, flag = false, other = false;
        for (const auto& line : ini.kv_vec) {
            if (!_wcsicmp(line.first.c_str(), L"allow_duplicate_hash")) continue;
            if (!_wcsicmp(line.first.c_str(), L"hash") && !hash)
                hash = !_wcsicmp(line.second.c_str(), L"7654079a282f280f");
            else if (!_wcsicmp(line.first.c_str(), L"$scale_preview_ui_seen") && !flag)
                flag = line.second == L"1";
            else
                other = true;
        }
        if (hash && flag && !other) names.push_back(ini.ini_namespace);
    }
    return names;
}

// HideUI v37 has a text PS with five independently switchable areas. Only the
// complete preset has a native counterpart. Do not alias every text draw to its hash.
std::wstring HideUiNamespace()
{
    const wstring custom = L"CustomShaderUIDOFF";
    for (const auto& [section, ini] : ini_sections) {
        if (_wcsnicmp(section.c_str(), L"ShaderOverride", 14) || ini.ini_namespace.empty()) continue;
        const auto& lines = ini.kv_vec;
        if (lines.size() != 4 || _wcsicmp(lines[0].first.c_str(), L"hash") ||
            _wcsicmp(lines[0].second.c_str(), L"27c40f8156ed5d63") ||
            _wcsicmp(lines[1].raw_line.c_str(), L"if $UID == 1 && $\\WWMIv1\\enable_mods") ||
            _wcsicmp(lines[2].first.c_str(), L"run") || _wcsicmp(lines[2].second.c_str(), custom.c_str()) ||
            _wcsicmp(lines[3].raw_line.c_str(), L"endif")) continue;
        wstring fq;
        if (!get_namespaced_section_name_lower(&custom, &ini.ini_namespace, &fq)) continue;
        const auto* file = GetIniWstring(fq.c_str(), L"ps");
        const auto* draw = GetIniWstring(fq.c_str(), L"draw");
        if (file && draw && !_wcsicmp(file->c_str(), L"225fe38faba0aaa7-ps_replace.txt") &&
            !_wcsicmp(draw->c_str(), L"from_caller")) return ini.ini_namespace;
    }
    return {};
}
} // namespace
