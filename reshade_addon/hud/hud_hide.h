#pragma once
// The game's interface left out of the picture while asked for: a clean view for screenshots. Menus are interface too.
#include <atomic>
#include <reshade.hpp>
#include "../hooks/dxil_psv.h"

class HudHide {
public:
    // A pipeline that draws interface elements: UE4's own (Slate's vertices), or the game's (the inputs its UI
    // materials share with the UID text, hud/uid_hide.cpp). Asked of every pipeline as it is made.
    static bool DrawsUi(
        const reshade::api::input_element* layout, uint32_t layout_count, const DxilShape* pixel_shader);
    bool On() const { return on_.load(std::memory_order_relaxed); }
    void Set(bool on) { on_.store(on, std::memory_order_relaxed); }
    // This draw puts an interface element on the screen's own target: not into the scene, and not into a texture.
    bool Drops(reshade::api::command_list* cmd_list) const;

private:
    std::atomic<bool> on_{ false };
};
inline HudHide g_hud_hide;
