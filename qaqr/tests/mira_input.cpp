// The free camera's hold on the keys and the mouse (camera_input.cpp): first what it asks of ReShade, with a made-up
// window, then the real thing. input.exe stands beside a ReShade64.dll named dxgi.dll, registers itself as its add-on,
// and plays a game that reads window messages, on a desktop of its own. No key is pressed and the cursor stays.
#include "mira.h"
#include "silent.h"
#include "../../reshade_addon/mira/camera_input.h"
#include "Mira/Camera.h"
#include "Mira/Keys.h"
#include "../../third_party/3Dmigoto/qaqr/tests/camera_unreal.h"
#include <Xinput.h>
#include <dxgi1_6.h>
#include <numeric>

int failures = 0;

namespace {
namespace Camera = Mira::Camera;
using MiraDx12::InputTaker;

struct MadeUp final : InputTaker::Window {
    std::bitset<256> down, heard;
    InputTaker::Cursor at{ 500, 300, 0 };
    std::vector<uint32_t> let_go;
    int centered = 0, kept = 0;
    bool Down(uint32_t key) override { return down[key]; }
    bool Heard(uint32_t key) override { return heard[key]; }
    InputTaker::Cursor Look() override { return at; }
    void Size(int& width, int& height) override { width = 1000, height = 600; }
    void LetGo(uint32_t key) override { let_go.push_back(key); }
    void Center() override { ++centered; }
    void Keep() override { ++kept; }
};

void Asked()
{
    InputTaker taker;
    MadeUp w;
    w.down.set('W');
    w.down.set(VK_LBUTTON);
    w.down.set(VK_LSHIFT);
    w.down.set(VK_SHIFT);
    taker.Present(w, 1 / 60.);
    // The game has to read that they came up before ReShade keeps anything from it.
    CHECK(w.let_go == (std::vector<uint32_t>{ VK_LBUTTON, 'W', VK_LSHIFT }) && w.centered == 1 && !w.kept && !taker.Keeps());
    w.down.reset();
    for (int i = 0; i < 4; ++i) taker.Present(w, 1 / 60.);
    CHECK(taker.Keeps() && w.kept >= 2 && w.let_go.size() == 3);
    w.at = { 520, 290, 2 };
    auto m = taker.Present(w, 1 / 60.);
    CHECK(m.right == 20 && m.down == -10 && m.wheel == 2);
    w.at.wheel = 0;
    m = taker.Present(w, 1 / 60.);
    CHECK(m.right == 0 && m.down == 0 && m.wheel == 0);
    // At the edge of the screen it goes on turning, until the mouse comes back.
    w.at.x = 999;
    m = taker.Present(w, 0.01);
    CHECK(std::abs(m.right - (479 + 9)) < .01f);
    m = taker.Present(w, 0.01);
    CHECK(std::abs(m.right - 9) < .01f && m.down == 0);
    w.at.x = 990;
    m = taker.Present(w, 0.01);
    CHECK(m.right == -9);
    w.at.y = -3; // a window that is not at the top of the screen
    taker.Present(w, 0.01);
    m = taker.Present(w, 0.01);
    CHECK(std::abs(m.down + 9) < .01f);
    w.heard.set('E');
    w.heard.set(VK_SHIFT);
    taker.Present(w, 0.01);
    CHECK(taker.Keys()['E'] && taker.Keys()[VK_LSHIFT] && taker.Keys()[VK_SHIFT] && !taker.Keys()['W'] && !taker.Leaks());
    w.down.set('E'); // the system says so too: nothing is kept
    taker.Present(w, 0.01);
    CHECK(taker.Leaks());
    taker.Stop();
    CHECK(!taker.Keeps() && taker.Keys().none());
    // A cursor that lies at the edge from the start turns nothing.
    w.down.reset();
    w.at = { 0, 300, 0 };
    for (int i = 0; i < 6; ++i) m = taker.Present(w, 0.01);
    CHECK(taker.Keeps() && m.right == 0);
}

HWND g_window = nullptr;
bool g_held[256]{};
std::vector<std::pair<UINT, WPARAM>> g_heard;

HWND WINAPI Foreground()
{
    return g_window;
}
SHORT WINAPI Held(int key)
{
    return g_held[key & 255] ? (SHORT)0x8000 : 0;
}
LRESULT CALLBACK Procedure(HWND window, UINT message, WPARAM w, LPARAM l)
{
    if ((message >= WM_KEYFIRST && message <= WM_KEYLAST) || (message >= WM_MOUSEFIRST && message <= WM_MOUSELAST)) {
        g_heard.emplace_back(message, w);
        return 0;
    }
    return DefWindowProcW(window, message, w, l);
}
void Answer(const char* name, void* with)
{
    auto* const base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    const auto& nt = *reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    auto* entry = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(
        base + nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress);
    for (; entry->Name; ++entry) {
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + entry->OriginalFirstThunk);
        auto* slots = reinterpret_cast<IMAGE_THUNK_DATA*>(base + entry->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++slots) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal) ||
                strcmp(reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData)->Name, name))
                continue;
            DWORD old = 0;
            VirtualProtect(&slots->u1.Function, 8, PAGE_READWRITE, &old);
            slots->u1.Function = reinterpret_cast<ULONGLONG>(with);
            return;
        }
    }
    REQUIRE(!"the import is there");
}
bool Hooked(const wchar_t* library, const char* name)
{
    const HMODULE module = LoadLibraryW(library);
    const auto* const code = module ? reinterpret_cast<const uint8_t*>(GetProcAddress(module, name)) : nullptr;
    return code && code[0] == 0xE9;
}

// A game, as far as the camera and ReShade see one.
struct Game {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<IDXGISwapChain3> swap;
    unreal::Rng rng{ 8 };
    unreal::Camera now, before;
    std::vector<int> order, gaps;
    int frame = 0;
    Camera::Kind seen{};

    Game()
    {
        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter> adapter;
        REQUIRE(SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) && SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))));
        REQUIRE(SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device))));
        const D3D12_COMMAND_QUEUE_DESC qd{};
        REQUIRE(SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))));
        WNDCLASSW type{};
        type.lpfnWndProc = Procedure;
        type.hInstance = GetModuleHandleW(nullptr);
        type.lpszClassName = L"MiraInputTest";
        RegisterClassW(&type);
        g_window = CreateWindowW(type.lpszClassName, L"", WS_POPUP | WS_VISIBLE, 0, 0, 640, 360, nullptr, nullptr, type.hInstance, nullptr);
        REQUIRE(g_window);
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = 640;
        sd.Height = 360;
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        ComPtr<IDXGISwapChain1> made;
        REQUIRE(SUCCEEDED(factory->CreateSwapChainForHwnd(queue.Get(), g_window, &sd, nullptr, nullptr, &made)));
        REQUIRE(SUCCEEDED(made.As(&swap)));
        now.at[0] = 50000;
        now.at[1] = -8000;
        now.at[2] = 900;
        order.resize(unreal::view(now, now, 0, rng).size());
        std::iota(order.begin(), order.end(), 0);
        gaps.assign(order.size(), 0);
    }
    void Step()
    {
        for (MSG m; PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE);) DispatchMessageW(&m);
        before = now;
        now.yaw += unreal::uniform(rng, -1, 1);
        now.pitch = std::clamp(now.pitch + unreal::uniform(rng, -1, 1), -40., 20.);
        for (auto& x : now.at) x += float(unreal::uniform(rng, -4, 4));
        unreal::jitter(now, ++frame, true);
        auto view = unreal::lay_out(unreal::view(now, before, frame, rng), order, gaps, 512, rng);
        seen = Camera::Patch(view.data(), 512 * 16);
        // The step of the add-on, and ReShade's in the present.
        Camera::Frame(false, 640, 360);
        MiraDx12::InputStep();
        REQUIRE(SUCCEEDED(swap->Present(0, 0)));
        Sleep(2);
    }
    void Steps(int n)
    {
        for (int i = 0; i < n; ++i) Step();
    }
};
size_t Said(UINT message, WPARAM w)
{
    return std::ranges::count(g_heard, std::pair{ message, w });
}

void Played()
{
    Answer("GetForegroundWindow", reinterpret_cast<void*>(&Foreground));
    Answer("GetAsyncKeyState", reinterpret_cast<void*>(&Held));
    REQUIRE(reshade::register_addon(GetModuleHandleW(nullptr)));
    MiraDx12::RegisterInputEvents();
    Game game;
    const auto post = [](UINT message, WPARAM w = 0, LPARAM l = 0) { PostMessageW(g_window, message, w, l); };
    const LPARAM again = 1u << 30 | 1, up = (LPARAM)(3u << 30 | 1);
    Camera::Act(Camera::Action::On); // wakes the module, which has no key in its settings
    for (int i = 0; i < 60; ++i) game.Step();
    CHECK(Camera::GetStatus().ready && !Camera::IsOn());
    post(WM_KEYDOWN, 'W', 1);
    post(WM_LBUTTONDOWN, MK_LBUTTON);
    game.Steps(2);
    CHECK(Said(WM_KEYDOWN, 'W') == 1 && Said(WM_LBUTTONDOWN, MK_LBUTTON) == 1);
    printf("  ReShade has its hooks in PeekMessageW %d, GetAsyncKeyState %d, GetRawInputBuffer %d; in XInputGetState %d\n",
        Hooked(L"user32.dll", "PeekMessageW"), Hooked(L"user32.dll", "GetAsyncKeyState"),
        Hooked(L"user32.dll", "GetRawInputBuffer"), Hooked(L"xinput1_4.dll", "XInputGetState"));

    // It takes off with a key and a button held. Both come up for the game, in which ReShade alone would leave the button.
    g_heard.clear();
    g_held['W'] = g_held[VK_LBUTTON] = true;
    CHECK(Camera::Act(Camera::Action::On) == Camera::Answer::Done);
    game.Steps(2);
    g_held['W'] = g_held[VK_LBUTTON] = false;
    game.Steps(6);
    CHECK(Camera::IsOn() && Said(WM_KEYUP, 'W') == 1 && Said(WM_LBUTTONUP, 0) == 1);
    g_heard.clear();
    post(WM_KEYDOWN, 'W', again);
    post(WM_LBUTTONDOWN, MK_LBUTTON);
    post(WM_LBUTTONUP);
    post(WM_MOUSEMOVE, 0, MAKELPARAM(20, 20));
    const float before = Camera::GetStatus().away;
    game.Steps(40);
    CHECK(g_heard.empty());
    // W is the camera's now: it is heard though the system tells everybody that no key is down.
    CHECK(Mira::KeyDown('W') && !Mira::KeyDown('E') && Camera::GetStatus().away > before + .05f);
    printf("  flown %.2f m with a key that only ReShade knows of\n", Camera::GetStatus().away);
    BYTE table[256]{};
    table[VK_CAPITAL] = 1;
    SetKeyboardState(table);
    printf("  while the input is kept, GetKeyState tells the add-on of a switched on lock: %d\n", GetKeyState(VK_CAPITAL));
    const float fov = Camera::GetStatus().fov;
    post(WM_MOUSEWHEEL, MAKEWPARAM(0, 3 * WHEEL_DELTA));
    game.Steps(4);
    CHECK(Camera::GetStatus().fov < fov - 5 && g_heard.empty());
    // F7 by its message alone ends it, and the game hears of the next key.
    post(WM_KEYUP, 'W', up);
    post(WM_KEYDOWN, VK_F7, 1);
    game.Steps(4);
    CHECK(!Camera::IsOn());
    post(WM_KEYUP, VK_F7, up);
    game.Steps(3);
    g_heard.clear();
    post(WM_KEYDOWN, 'D', 1);
    post(WM_MOUSEMOVE, 0, MAKELPARAM(30, 30));
    post(WM_KEYUP, 'D', up);
    game.Steps(2);
    CHECK(Said(WM_KEYDOWN, 'D') == 1 && Said(WM_KEYUP, 'D') == 1 && Said(WM_MOUSEMOVE, 0) == 1 && !Mira::KeyDown('W'));
    // While it rests, and with the add-on off, everything is the game's.
    Camera::Act(Camera::Action::On);
    game.Steps(8);
    Camera::Act(Camera::Action::Hold);
    game.Steps(3);
    g_heard.clear();
    post(WM_KEYDOWN, 'D', 1);
    game.Steps(2);
    CHECK(Said(WM_KEYDOWN, 'D') == 1);
    Camera::Act(Camera::Action::Resume);
    game.Steps(8);
    g_heard.clear();
    post(WM_KEYDOWN, 'Q', 1);
    game.Steps(2);
    CHECK(g_heard.empty());
    g_addon.disabled = true;
    game.Steps(3);
    post(WM_KEYDOWN, 'Q', 1);
    game.Steps(2);
    CHECK(Said(WM_KEYDOWN, 'Q') == 1);
    g_addon.disabled = false;
}
} // namespace

int wmain()
{
    Asked();
    const HDESK desktop = CreateDesktopW(L"MiraInputTest", nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    REQUIRE(desktop && SetThreadDesktop(desktop));
    Played();
    printf(failures ? "%d failures\n" : "the input of the free camera: all passed\n", failures);
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), failures ? 1 : 0);
}
