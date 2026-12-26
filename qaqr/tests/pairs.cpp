// From an x64 Developer PowerShell after building Release:
// cl /nologo /std:c++20 /EHsc /O2 /DNOMINMAX /Ireshade_addon/sdk/include /Ireshade_addon/sdk/deps/imgui
//   /Ibuild_addon/3dm_src /Fobuild_addon/pairs.obj /Febuild_addon/pairs.exe qaqr/tests/pairs.cpp
#include "../../reshade_addon/mods/shader_alias.cpp"
#include <cassert>

Addon g_addon;
ShapekeyToggles g_sk_toggles;
DrawToggles g_draw_toggles;
CommandListRegistry g_command_lists;
CmdRT& CommandListRegistry::Rt(const void*)
{
    static CmdRT rt{};
    return rt;
}
void logger::write(const char*, ...) {}

namespace {
uint64_t version = 1;
std::unordered_set<uint64_t> overrides;
std::unordered_set<uint64_t> registered;
std::vector<uint64_t> dispatched;
unsigned probes = 0;
}

uint64_t PortApi::OverrideHashesVersion() { return version; }
bool PortApi::ShaderOverrideMatches(uint64_t hash)
{
    ++probes;
    return overrides.contains(hash);
}
void PortApi::RegisterShaderHash(uint64_t hash) { registered.insert(hash); }
void PortApi::ShaderOverrideSection(uint64_t, wchar_t*, size_t) {}
bool PortApi::DispatchShaderOverride(uint64_t hash, DrawInfo* draw)
{
    assert(overrides.contains(hash));
    dispatched.push_back(hash);
    draw->skip = true;
    return true;
}

int main()
{
    const auto root = fs::temp_directory_path() / ("wwmi-pairs-" + std::to_string(GetCurrentProcessId()));
    const auto pairs = root / "pairs";
    if (!fs::create_directory(root) || !fs::create_directory(pairs)) return 1;
    g_addon.data_dir = root.wstring();

    constexpr uint64_t ui = 0x7762dc8aebf81a28ull;
    constexpr uint64_t original = 0x409aa7c153800294ull;
    constexpr uint64_t custom = 0x1111222233334444ull;
    overrides.insert(custom);
    assert(AliasShaderHashAlways(ui) == original && ShaderOverridesNone(0, ui, 0));
    const auto first = pairs / "A.shaderpairs";
    const auto second = pairs / "b.shaderpairs";
    const auto disabled = pairs / "DISABLED_a.shaderpairs";
    std::ofstream(second) << "7762dc8aebf81a28 9999999999999999\n";
    std::ofstream(disabled) << "0123456789abcdef 1111222233334444\n";
    std::ofstream(first) << "\xef\xbb\xbf" "7762DC8AEBF81A28 1111222233334444 # external override\n"
                            "0123456789abcdef +123456789abcdef\n";
    ReloadShaderPairs();
    assert(AliasShaderHash(ui) == custom && registered.contains(custom));
    assert(AliasShaderHashAlways(0x0123456789abcdefull) == 0x0123456789abcdefull);
    assert(!ShaderOverridesNone(0, ui, 0));
    const auto before = probes;
    assert(RunShaderOverrides(ui) && dispatched == std::vector<uint64_t>{custom});
    assert(AliasShaderHash(ui) == custom && !ShaderOverridesNone(0, ui, 0) && probes == before);
    overrides.insert(ui);
    ++version;
    dispatched.clear();
    assert(AliasShaderHash(ui) == ui && RunShaderOverrides(ui));
    assert(dispatched == std::vector<uint64_t>({ui, custom}));
    overrides.erase(ui);
    ++version;
    g_sk_toggles.shader_hash_alias = false;
    assert(ShaderOverridesNone(0, ui, 0) && !RunShaderOverrides(ui));
    g_sk_toggles.shader_hash_alias = true;
    assert(!ShaderOverridesNone(0, ui, 0));

    fs::remove(first);
    std::thread reload([] { ReloadShaderPairs(); });
    reload.join();
    assert(ShaderOverridesNone(0, ui, 0) && AliasShaderHash(ui) == 0x9999999999999999ull);
    fs::remove(second);
    ReloadShaderPairs();
    assert(AliasShaderHash(ui) == original);
    fs::remove(disabled);
    fs::remove(pairs);
    fs::remove(root);
    puts("Shader pair reload, conflicts, dispatch and cache invalidation passed.");
}
