#pragma once
// WWMI's own keys and messages: its guides (F12, Ctrl+F12), the compatibility mode (Alt+F12), the note a toggle shows
// and the mod errors that X hides, all drawn by WWMI's text printer in the [Present] list. What its texts say of
// DirectX 11 alone is replaced, and the key that shows the unmodified game while held is read from d3dx.ini.
#include <atomic>

class WwmiUi {
public:
    // Of the keys WWMI's core binds, the ones that act here. F6 is the add-on's: it stops all mod work, not one
    // variable's share of it. F10 reloads, and the add-on never shows the first-run guide it would dismiss.
    static bool KeyActs(const wchar_t* ns, const wchar_t* section);
    // Present thread, before the [Present] lists: the texts of a freshly loaded configuration, and a toggle's note.
    void Tick();
    void NoteAddonOn() { note_.store(true, std::memory_order_relaxed); }
    // [Hunting] show_original as a virtual key, 0 = none: a plain key only, held to see the game without mods.
    int ShowOriginalKey() const { return show_original_.load(std::memory_order_relaxed); }

private:
    void Texts();
    unsigned gen_ = ~0u; // the load the texts were written for
    std::atomic<bool> note_{ false };
    std::atomic<int> show_original_{ 0 };
};
inline WwmiUi g_wwmi_ui;
