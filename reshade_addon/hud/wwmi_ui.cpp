// WWMI's keys, guides and notes. See wwmi_ui.h.
#include "wwmi_ui.h"
#include "../build_stamp.h"
#include "../core/log.h"
#include "../migoto/port_api.h"
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>

namespace {
constexpr wchar_t kNs[] = L"WWMIv1";

// The text printer's font has ASCII only.
constexpr char kUserGuide[] = "Wuthering Waves Model Importer on DirectX 12\n"
                              "\n"
                              "Mod Installation:\n"
                              "1. Extract mod's archive\n"
                              "2. Put extracted folder into the Mods folder\n"
                              "3. Press F10\n"
                              "\n"
                              "Hotkeys:\n"
                              "[F12]: Toggle this User Guide\n"
                              "[F6]: Turn the add-on off and on\n"
                              "[F9]: Show the game without mods while held\n"
                              "[F10]: Reload mods and save their settings\n"
                              "[Ctrl]+[Alt]+[F10]: Reset mod settings and reload\n"
                              "[Alt]+[F12]: Toggle 0.6.X Compatibility Mode\n"
                              "[Home]: ReShade, with the settings in its wwmi-dx12 window\n"
                              "[Ctrl]+[F12]: Toggle the guide for mod developers\n"
                              "\n"
                              "Texture missing on a character? Open that character's screen once.\n"
                              "\n"
                              "Press F12 to hide this message";

constexpr char kDeveloperGuide[] = "For mod developers, on DirectX 12\n"
                                   "\n"
                                   "Hunting mode, shader dumps and frame dumps are not here: find hashes with the "
                                   "game on DirectX 11. Mesh, texture and constant buffer hashes are the same on "
                                   "both.\n"
                                   "\n"
                                   "The game's shaders have other hashes here. Name the DirectX 11 ones: the pairs "
                                   "the add-on knows, and those in wwmi_dx12\\pairs, translate them.\n"
                                   "\n"
                                   "Errors of your ini are in wwmi_dx12_addon.log, with Debug log on in the "
                                   "wwmi-dx12 window of ReShade ([Home]).\n"
                                   "\n"
                                   "Press CTRL+F12 to hide this message";

int PlainKey(const wchar_t* binding)
{
    std::wstring text(binding);
    int vk = 0;
    wchar_t* at = nullptr;
    for (wchar_t* t = wcstok_s(text.data(), L" \t", &at); t; t = wcstok_s(nullptr, L" \t", &at)) {
        if (_wcsnicmp(t, L"no_", 3) == 0) continue;
        const int key = PortApi::KeyOf(t);
        if (key <= 0 || vk) return 0; // more than one key, or a modifier with it
        vk = key;
    }
    return vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU ? 0 : vk;
}
} // namespace

bool WwmiUi::KeyActs(const wchar_t* ns, const wchar_t* section)
{
    if (_wcsicmp(ns, L"Debugger") == 0) return false;
    if (_wcsicmp(ns, kNs) != 0) return true;
    for (const wchar_t* const off : { L"Key\\WWMIv1\\ToggleMods", L"Key\\WWMIv1\\HideFirstRunNotification" })
        if (section && _wcsicmp(section, off) == 0) return false;
    return section != nullptr;
}

void WwmiUi::Texts()
{
    char shipped[64] = {};
    const wchar_t* const banner = L"resource\\wwmiv1\\versionnotification";
    if (!PortApi::BufferInitialData(banner, shipped, sizeof shipped - 1)) {
        logger::write("BANNER: WWMI's VersionNotification buffer not found -- its texts stay as shipped");
        return;
    }
    size_t k = 0;
    if (strncmp(shipped, "WWMI ", 5) == 0)
        for (k = 5; shipped[k] && shipped[k] != ' ' && shipped[k] != '\n';) ++k;
    shipped[k] = 0;
    char text[128];
    snprintf(text, sizeof text, "%s, WWMI-DX12 %s\n(PRESS F12 TO SHOW GUIDE)", k ? shipped : "WWMI", WWMI_VERSION);
    const bool ok = PortApi::SetBufferText(banner, text) &
        PortApi::SetBufferText(L"resource\\wwmiv1\\userguide", kUserGuide) &
        PortApi::SetBufferText(L"resource\\wwmiv1\\huntingmodeguide", kDeveloperGuide);
    logger::write("BANNER: WWMI's startup banner reads '%s', WWMI-DX12 %s%s", k ? shipped : "WWMI", WWMI_VERSION,
        ok ? "" : " -- a text of this WWMI version is named otherwise and stays as shipped");
}

void WwmiUi::Tick()
{
    if (const unsigned gen = PortApi::LoadGeneration(); gen != gen_) {
        gen_ = gen;
        Texts();
        wchar_t key[128] = {};
        const bool named = PortApi::GetSectionValue(L"Hunting", L"show_original", key, std::size(key));
        show_original_.store(named ? PlainKey(key) : 0, std::memory_order_relaxed);
    }
    if (note_.exchange(false, std::memory_order_relaxed)) {
        PortApi::SetVarNs(kNs, L"option_toggle_time", PortApi::EngineTime());
        PortApi::SetVarNs(kNs, L"show_option_toggle_widget", PortApi::GetVarNs(kNs, L"enum_widget_mods_display", 0.f));
    }
}
