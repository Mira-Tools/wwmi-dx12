#include "CommandList.h"
#include "input.h"
#include "port_keygate.h"

void PortOptimiseCommandLists(HackerDevice* device);
void PortRegisterKeyBinding(const wchar_t* section, LPCWSTR ini_key, const wchar_t* key_name,
    shared_ptr<InputListener> listener, int auto_repeat, int down_delay, int up_delay,
    InputDisableScope input_disable_scope = InputDisableScope::INVALID);

#define optimise_command_lists PortOptimiseCommandLists
#define RegisterKeyBinding(...) PortRegisterKeyBinding(id, __VA_ARGS__)

#include "IniHandler.cpp"

#undef optimise_command_lists
#undef RegisterKeyBinding

void PortOptimiseCommandLists(HackerDevice* device)
{
    MigotoPort::WrapObservedCommands(registered_command_lists);
    optimise_command_lists(device);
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

    for (auto& kv : ini_sections) {
        const IniSection& s = kv.second;
        const wstring&    file = s.ini_path.empty() ? s.ini_namespace : s.ini_path;
        if (_wcsicmp(file.c_str(), rel.c_str()) != 0)
            continue;
        *ret = s.ini_namespace;
        return !ret->empty();
    }
    return false;
}

static bool CustomShaderPsFile(const wstring& section, wstring* ret)
{
    const wstring* file = GetIniWstring(section.c_str(), L"ps");
    const wstring base = MigotoPort::MigotoDir();
    if (!file || base.empty()) return false;
    wstring ns;
    if (get_namespaced_section_path(section.c_str(), &ns) && !ns.empty()) {
        *ret = base + ns + *file;
        if (GetFileAttributes(ret->c_str()) != INVALID_FILE_ATTRIBUTES) return true;
    }
    *ret = base + *file;
    return true;
}

bool PortCustomPixelShaderFile(const void* ps, wstring* ret)
{
    for (const auto& kv : customShaders)
        if (ps && static_cast<const void*>(kv.second.ps) == ps) return CustomShaderPsFile(kv.first, ret);
    return false;
}

bool PortCustomShaderPsFile(const CustomShader* cs, wstring* ret)
{
    for (const auto& kv : customShaders)
        if (cs && &kv.second == cs) return CustomShaderPsFile(kv.first, ret);
    return false;
}

void PortForEachIniFile(void (*cb)(const wstring& rel_path, const wstring& ns, void* user), void* user)
{
    std::set<wstring, WStringInsensitiveLess> seen;
    for (auto& kv : ini_sections) {
        const IniSection& s = kv.second;
        const wstring&    file = s.ini_path.empty() ? s.ini_namespace : s.ini_path;
        if (file.empty() || !seen.insert(file).second)
            continue;
        cb(file, s.ini_namespace, user);
    }
}

// One of the DX11 preview shaders also has visibility commands on it. The DX12
// backdrop identifies the menu, not that specific draw, so never dispatch the hash.
std::vector<std::wstring> PortMenuPreviewObservers()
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
std::wstring PortHideUiNamespace()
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
