// The keys and the mouse for the free camera alone (Mira/Camera.h Takes), by what ReShade offers add-ons for their own
// windows: effect_runtime::block_input_next_frame. Its hooks are there anyway, this add-on has none. They keep window
// messages, raw input, GetKeyState, GetAsyncKeyState and GetKeyboardState from the game, but not XInput, and not only
// from the game: the add-on's own look at the keys goes through Mira/Keys.h meanwhile.
#include "camera_input.h"
#include "mira_parts.h"
#include "../addon/addon.h"
#include "../core/log.h"
#include "Mira/Camera.h"
#include "Mira/Keys.h"
#include <algorithm>
#include <atomic>

namespace MiraDx12 {

using namespace reshade::api;

namespace {
constexpr uint32_t kMouseKeys[] = { VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2 };
// The presents it takes until the game has surely read what was posted to it. ReShade would keep a button's release.
constexpr int kUntilRead = 3;
// The cursor cannot be put back while ReShade keeps the game from doing so, and ends at the edge of the screen. The view
// turns on there as long as it stays: in counts a second, as much as a calm hand.
constexpr float kEdgeCounts = 900;

bool IsMouse(uint32_t key)
{
    return std::ranges::find(kMouseKeys, key) != std::end(kMouseKeys);
}
// ReShade knows the modifiers by the messages, which do not name the side.
uint32_t Unsided(uint32_t key)
{
    switch (key) {
    case VK_LSHIFT:
    case VK_RSHIFT: return VK_SHIFT;
    case VK_LCONTROL:
    case VK_RCONTROL: return VK_CONTROL;
    case VK_LMENU:
    case VK_RMENU: return VK_MENU;
    default: return key;
    }
}
} // namespace

void InputTaker::Stop()
{
    state_ = State::Idle;
    keys_.reset();
}

InputTaker::Motion InputTaker::Present(Window& w, double seconds)
{
    Motion out;
    if (state_ == State::Idle) {
        // What the game saw go down comes up for it, and is not pressed again when it is still held afterwards.
        for (uint32_t k = 1; k < 255; ++k)
            if (k != VK_CANCEL && k != VK_SHIFT && k != VK_CONTROL && k != VK_MENU && w.Down(k)) w.LetGo(k);
        w.Center();
        state_ = State::LettingGo;
        wait_ = kUntilRead;
        leaks_ = looked_ = edge_x_ = edge_y_ = false;
    }
    if (state_ == State::LettingGo && --wait_ > 0) return out;
    w.Keep();
    const Cursor at = w.Look();
    if (state_ == State::LettingGo) { // from here on
        state_ = State::Keeping;
        last_ = at;
        return out;
    }
    for (uint32_t k = 1; k < 255; ++k) {
        const bool heard = w.Heard(Unsided(k));
        keys_.set(k, heard);
        leaks_ = leaks_ || (looked_ && heard && !IsMouse(k) && w.Down(k));
    }
    looked_ = true;
    int width = 0, height = 0;
    w.Size(width, height);
    const auto way = [&](int now, int before, int size, bool& edge) {
        const int moved = now - before;
        const int side = now <= 0 ? -1 : size > 1 && now >= size - 1 ? 1 : 0;
        edge = side && (edge || moved * side > 0);
        return (float)moved + (edge ? (float)side * kEdgeCounts * (float)std::clamp(seconds, 0.0, 0.1) : 0);
    };
    out.right = way(at.x, last_.x, width, edge_x_);
    out.down = way(at.y, last_.y, height, edge_y_);
    out.wheel = (float)at.wheel;
    last_ = at;
    return out;
}

namespace {

struct RuntimeWindow final : InputTaker::Window {
    effect_runtime* runtime;
    HWND window;
    explicit RuntimeWindow(effect_runtime* r)
        : runtime(r)
        , window(static_cast<HWND>(r->get_hwnd()))
    {
    }
    bool Down(uint32_t key) override { return GetAsyncKeyState((int)key) < 0; }
    bool Heard(uint32_t key) override { return runtime->is_key_down(key); }
    InputTaker::Cursor Look() override
    {
        uint32_t x = 0, y = 0;
        int16_t wheel = 0;
        runtime->get_mouse_cursor_position(&x, &y, &wheel);
        return { (int)x, (int)y, wheel };
    }
    void Size(int& width, int& height) override
    {
        RECT r{};
        GetClientRect(window, &r);
        width = r.right;
        height = r.bottom;
    }
    void LetGo(uint32_t key) override
    {
        if (IsMouse(key)) {
            POINT p{};
            GetCursorPos(&p);
            ScreenToClient(window, &p);
            const UINT message = key == VK_LBUTTON ? WM_LBUTTONUP
                : key == VK_RBUTTON                ? WM_RBUTTONUP
                : key == VK_MBUTTON                ? WM_MBUTTONUP
                                                   : WM_XBUTTONUP;
            const WPARAM which = message == WM_XBUTTONUP ? MAKEWPARAM(0, key == VK_XBUTTON2 ? XBUTTON2 : XBUTTON1) : 0;
            PostMessageW(window, message, which, MAKELPARAM(p.x, p.y));
            return;
        }
        // Alt as well: as a key of the system its release alone would open the menu of the window.
        const UINT scan = MapVirtualKeyW(key, MAPVK_VK_TO_VSC_EX);
        const bool extended = (scan & 0xFF00) == 0xE000 || (scan & 0xFF00) == 0xE100;
        PostMessageW(window, WM_KEYUP, Unsided(key),
            (LPARAM)(1u | (scan & 0xFF) << 16 | (extended ? 1u << 24 : 0u) | 3u << 30));
    }
    void Center() override
    {
        CURSORINFO cursor{ sizeof cursor };
        RECT r{};
        if (!GetCursorInfo(&cursor) || (cursor.flags & CURSOR_SHOWING) || !GetClientRect(window, &r)) return;
        POINT p{ r.right / 2, r.bottom / 2 };
        ClientToScreen(window, &p);
        SetCursorPos(p.x, p.y);
    }
    void Keep() override { runtime->block_input_next_frame(); }
};

InputTaker g_taker;
std::atomic<uint64_t> g_keys[4]{}; // as the last present found them
std::atomic<uint64_t> g_kept{ 0 }; // when that was, while ReShade keeps the input; else 0
std::atomic<uint64_t> g_stepped{ 0 }; // when a frame last went through the camera
std::atomic<bool> g_overlay_open{ false };

bool KeyIsDown(int key)
{
    if (GetAsyncKeyState(key) < 0) return true;
    // Nothing is down any longer where no present tells when it comes up.
    const uint64_t kept = g_kept.load(std::memory_order_acquire);
    return kept && key > 0 && key < 256 && (g_keys[key >> 6].load(std::memory_order_relaxed) >> (key & 63) & 1) &&
        GetTickCount64() - kept < 1000;
}

// In each of ReShade's presents, of frames made by frame generation too, before it decides about the input.
void OnOverlay(effect_runtime* runtime)
{
    const bool kept = g_taker.Keeps();
    const bool wanted = Mira::Camera::Takes() != Mira::Camera::Take::Nothing && !g_addon.disabled && !g_addon.faulted &&
        !g_overlay_open.load(std::memory_order_relaxed) &&
        GetTickCount64() - g_stepped.load(std::memory_order_relaxed) < 1000;
    // Of several windows only the one the player is in.
    if (wanted && GetAncestor(static_cast<HWND>(runtime->get_hwnd()), GA_ROOT) != GetForegroundWindow()) return;
    if (!wanted && !kept) {
        g_taker.Stop();
        return;
    }
    static LARGE_INTEGER s_last{}, s_second{};
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (!s_second.QuadPart) QueryPerformanceFrequency(&s_second);
    const double seconds = s_last.QuadPart ? (double)(now.QuadPart - s_last.QuadPart) / (double)s_second.QuadPart : 0;
    s_last = now;
    InputTaker::Motion m;
    if (wanted) {
        RuntimeWindow window(runtime);
        m = g_taker.Present(window, seconds);
    } else {
        g_taker.Stop();
    }
    const auto& keys = g_taker.Keys();
    for (uint32_t i = 0; i < 4; ++i) {
        uint64_t bits = 0;
        for (uint32_t b = 0; b < 64; ++b) bits |= (uint64_t)keys[i * 64 + b] << b;
        g_keys[i].store(bits, std::memory_order_relaxed);
    }
    g_kept.store(g_taker.Keeps() ? GetTickCount64() : 0, std::memory_order_release);
    if (m.right != 0 || m.down != 0 || m.wheel != 0) Mira::Camera::AddMouse(m.right, m.down, m.wheel);
    if (kept != g_taker.Keeps())
        logger::write(kept ? "CAMERAINPUT: the game has the keys and the mouse again"
                           : "CAMERAINPUT: ReShade keeps the keys and the mouse from the game");
    static bool s_told = false;
    if (g_taker.Leaks() && !s_told) {
        s_told = true;
        logger::write("CAMERAINPUT: ReShade lets the keys through to the game. Its setting \"Input processing\" has to "
                      "block all input when the overlay is visible");
    }
}

bool OnOpen(effect_runtime*, bool open, input_source)
{
    g_overlay_open.store(open, std::memory_order_relaxed);
    return false;
}
} // namespace

void RegisterInputEvents()
{
    Mira::key_state = KeyIsDown;
    reshade::register_event<reshade::addon_event::reshade_overlay>(OnOverlay);
    reshade::register_event<reshade::addon_event::reshade_open_overlay>(OnOpen);
}

void InputStep()
{
    g_stepped.store(GetTickCount64(), std::memory_order_relaxed);
}

} // namespace MiraDx12
