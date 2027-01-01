// The layer that reads and changes the game's own objects (Mira/unreal), in the add-on: this program runs itself once
// more under the name of the game, with the engine's made-up Unreal among its variables and a window like the game's on
// a desktop of its own. What it writes belongs beside WWMI, and not beside the program, which is the game's folder.
#include "../../third_party/3Dmigoto/qaqr/tests/fake_engine.h"
#include "mira.h"
#include "Mira/unreal/Runtime.h"
#include <atomic>
#include <thread>

namespace {
namespace fs = std::filesystem;
// As the game has them among its variables:
unreal_test::FakeRoots g_roots;
volatile DWORD g_threads[4];

void Write(const fs::path& path, std::string_view text)
{
    std::ofstream(path, std::ios::binary) << text;
}

std::string Until(Gpu& gpu, const Client& client, const std::string& words, std::string_view what)
{
    std::string reply;
    for (int i = 0; i < 2000 && (reply = Ask(gpu, client, words)).find(what) == reply.npos; ++i) Sleep(2);
    return reply;
}

// The thread that presents, which is not the one of the game's window.
void Present(const fs::path& folder)
{
    Gpu gpu;
    const fs::path root =
        Scripts(gpu, "objects", { { "d3dx.ini", "[System]\ncheck_foreground_window = 0\nconfig_initialization_delay = 0\n" } });
    for (int i = 0; i < 20; ++i) Frame(gpu);
    CHECK(Mira::Unreal::idle && !fs::exists(root / "mira-game.mark"));
    Client client;
    REQUIRE(client.Open());
    CHECK(Has(Ask(gpu, client, "status"), "\"game\"") && Has(Ask(gpu, client, "game"), "\"state\":\"off\""));
    CHECK(Has(Ask(gpu, client, "game find Actor"), "inactive"));

    Write(root / "mira-game.ini", "[game]\nobjects = on\n[weather]\nbrightness = -1\n");
    CHECK(Has(Ask(gpu, client, "settings game"), "\"read\":[\"game\"]"));
    CHECK(Has(Until(gpu, client, "game", "\"state\":\"ready\""), "\"calls\":true,\"thread\":true"));
    CHECK(!Mira::Unreal::idle && Has(Ask(gpu, client, "game find hero"), "\"name\":\"BP_Hero_C_0\""));
    CHECK(Has(Ask(gpu, client, "game class Actor"), "\"name\":\"RootComponent\""));
    for (const char* const feature : { "weather", "picture", "effects", "hud", "voice", "closeup", "ground", "guests" })
        CHECK(Has(Ask(gpu, client, std::string("game ") + feature), "\"ok\":true"));
    CHECK(Has(Ask(gpu, client, "game weather"), "{\"id\":\"brightness\",\"value\":\"-1\""));
    CHECK(fs::exists(root / "mira-game.mark"));
    Write(root / "mira-game.ini", "[game]\nobjects = perhaps\n");
    CHECK(Has(Ask(gpu, client, "settings game"), "\"problem\":\"objects is on or off\""));
    Write(root / "mira-game.ini", "[game]\nobjects = off\n");
    CHECK(Has(Ask(gpu, client, "settings game"), "\"read\":[\"game\"]"));
    CHECK(Has(Until(gpu, client, "game", "\"state\":\"off\""), "\"state\":\"off\""));
    for (int i = 0; i < 20; ++i) Frame(gpu);
    CHECK(Mira::Unreal::idle && !fs::exists(root / "mira-game.mark") && fs::exists(root / "mira-game-report.txt"));

    // On again through F10. The process ends, and the next start must not take that for a crash.
    Write(root / "mira-game.ini", "[game]\nobjects = on\n");
    Reload(gpu);
    CHECK(Has(Until(gpu, client, "game", "\"state\":\"ready\""), "\"state\":\"ready\"") && fs::exists(root / "mira-game.mark"));
    MiraDx12::ProcessExit();
    CHECK(!fs::exists(root / "mira-game.mark"));
    // The add-on is taken out while the game goes on: it leaves the game's thread and its window there.
    const auto t0 = GetTickCount64();
    MiraDx12::Shutdown();
    CHECK(GetTickCount64() - t0 < 1000);
    for (const auto& file : fs::directory_iterator(folder))
        if (file.path().extension() != ".exe") {
            printf("  %ls\n", file.path().c_str());
            CHECK(!"nothing is written beside the game");
        }
}
} // namespace

void TestObjects(bool play)
{
    wchar_t self[MAX_PATH];
    REQUIRE(GetModuleFileNameW(nullptr, self, MAX_PATH));
    if (!play) {
        const fs::path folder = fs::absolute("build_addon/mira-test/objects-game");
        const fs::path game = folder / L"Client-Win64-Shipping.exe"; // made up: the real one is not touched
        fs::remove_all(folder);
        fs::create_directories(folder);
        fs::copy_file(self, game);
        std::wstring line = L"\"" + game.wstring() + L"\" objects play";
        STARTUPINFOW start{ sizeof start };
        PROCESS_INFORMATION process{};
        REQUIRE(CreateProcessW(nullptr, line.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &start, &process));
        DWORD code = 1;
        if (WaitForSingleObject(process.hProcess, 120000) == WAIT_OBJECT_0) GetExitCodeProcess(process.hProcess, &code);
        else TerminateProcess(process.hProcess, 1);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        CHECK(!code);
        return;
    }
    const HDESK desktop = CreateDesktopW(L"MiraObjectsTest", nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    REQUIRE(desktop && SetThreadDesktop(desktop));
    unreal_test::FakeEngine engine({}, &g_roots);
    engine.StartGame();
    WNDCLASSW type{};
    type.lpfnWndProc = DefWindowProcW;
    type.hInstance = GetModuleHandleW(nullptr);
    type.lpszClassName = L"UnrealWindow";
    RegisterClassW(&type);
    REQUIRE(CreateWindowW(type.lpszClassName, L"Client", WS_POPUP | WS_VISIBLE, 0, 0, 64, 64, nullptr, nullptr, type.hInstance, nullptr));
    std::atomic<bool> done{ false };
    std::thread present([&] {
        SetThreadDesktop(desktop); // where it finds the window
        Present(fs::path(self).parent_path());
        done = true;
    });
    g_threads[1] = GetCurrentThreadId(), g_threads[2] = GetThreadId(present.native_handle());
    while (!done) {
        for (MSG message; PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE);) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        Sleep(1);
    }
    present.join();
    (void)g_threads[3];
    failures += unreal_test::g_failures;
}
