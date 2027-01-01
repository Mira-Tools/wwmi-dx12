#pragma once
// A frame of the add-on around its engine and its Mira modules on the software adapter: what the game, ReShade and
// EngineFrame do in the game, without any of them. Linked against the Release objects.
#include "../../reshade_addon/addon_common.h"
#include "../../reshade_addon/addon/addon.h"
#include "../../reshade_addon/core/frame_clock.h"
#include "../../reshade_addon/core/gpu_progress.h"
#include "../../reshade_addon/mira/mira.h"
#include "../../reshade_addon/mira/mira_parts.h"
#include "../../reshade_addon/mods/ib_hash.h"
#include "../../reshade_addon/mods/mod_set.h"
#include "../../reshade_addon/migoto/port_api.h"
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string_view>

extern int failures;
#define CHECK(x) \
    do { \
        if (!(x)) { \
            printf("%s:%d: %s\n", strrchr("/" __FILE__, '/') + 1, __LINE__, #x); \
            ++failures; \
        } \
    } while (0)
#define REQUIRE(x) \
    do { \
        if (!(x)) { \
            printf("%s:%d: %s -- cannot go on\n", strrchr("/" __FILE__, '/') + 1, __LINE__, #x); \
            exit(1); \
        } \
    } while (0)

struct Gpu {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    uint64_t value = 0;
    ComPtr<ID3D12InfoQueue> complaints; // of the debug layer, with MIRA_DEBUG_LAYER=1 in the environment

    explicit Gpu(bool hardware = false);
    void Begin();
    void Submit(); // and waits
    ComPtr<ID3D12Resource> Buffer(D3D12_HEAP_TYPE heap, uint64_t bytes, D3D12_RESOURCE_STATES state,
        D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE);
    // In a default heap, in the state that buffers the game draws from are in.
    ComPtr<ID3D12Resource> Filled(const void* data, uint64_t bytes);
    std::vector<uint8_t> Bytes(ID3D12Resource* res, uint64_t bytes, D3D12_RESOURCE_STATES state);
};

// As much of ReShade's device and command list as is asked of them here: their first virtual functions.
struct FakeApi {
    const void* const* table;
    IUnknown* native;
    explicit FakeApi(IUnknown* of);
    device* Device() { return reinterpret_cast<device*>(this); }
    command_list* List() { return reinterpret_cast<command_list*>(this); }
};

// A folder for the engine, with what `files` writes, and the engine loaded from it.
std::filesystem::path Scripts(
    Gpu& gpu, const char* name, std::initializer_list<std::pair<const char*, std::string_view>> files);
// A [TextureOverride] section's own name for the engine, by its namespace and the rest of its name.
std::wstring Section(const wchar_t* ns, const wchar_t* name);
// What EngineFrame::Tick and FrameStepper::Step do around the modules. Returns the milliseconds that their own
// step took.
double Frame(Gpu& gpu);
void Reload(Gpu& gpu); // F10
// One more in `count` once nobody holds this object any longer.
void Watch(ID3D12Resource* res, int* count);

// A tool on the control channel.
struct Client {
    HANDLE pipe = INVALID_HANDLE_VALUE;
    bool Open()
    {
        const std::wstring name = L"\\\\.\\pipe\\XXMI.Control." + std::to_wstring(GetCurrentProcessId());
        pipe = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        DWORD mode = PIPE_READMODE_MESSAGE;
        return pipe != INVALID_HANDLE_VALUE && SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr);
    }
    std::string Ask(const std::string& words) const
    {
        const std::string request = "xxmi/1 t " + words;
        DWORD n = 0;
        std::string reply(70000, 0);
        if (!WriteFile(pipe, request.data(), (DWORD)request.size(), &n, nullptr) ||
            !ReadFile(pipe, reply.data(), (DWORD)reply.size(), &n, nullptr))
            return "no reply, error " + std::to_string(GetLastError());
        reply.resize(n);
        return reply;
    }
};
// Asks on a thread of its own while frames go on, as a tool beside the game does.
std::string Ask(Gpu& gpu, const Client& client, const std::string& words);
inline bool Has(const std::string& reply, std::string_view what)
{
    if (reply.find(what) != reply.npos) return true;
    printf("  no %.*s in %s\n", (int)what.size(), what.data(), reply.c_str());
    return false;
}
