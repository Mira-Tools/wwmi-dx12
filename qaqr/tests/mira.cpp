// The modules shared with the Direct3D 11 runtime, in the add-on. Each part is a run of its own: mira.exe <part>.
#include "mira.h"
#include "silent.h"
#include "../../reshade_addon/core/log.h"
#include <chrono>
#include <dxgi1_6.h>
#include <thread>

int failures = 0;
extern HMODULE migoto_handle;

namespace {
// Counts an object that goes, whoever held it last.
struct Gone final : IUnknown {
    ULONG users = 1;
    int* count;
    explicit Gone(int* c)
        : count(c)
    {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override
    {
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++users; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG left = --users;
        if (!left) {
            ++*count;
            delete this;
        }
        return left;
    }
};
} // namespace

Gpu::Gpu(bool hardware)
{
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<ID3D12Debug> debug;
    if (GetEnvironmentVariableW(L"MIRA_DEBUG_LAYER", nullptr, 0)) {
        REQUIRE(SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))); // Windows has it as the feature Graphics Tools
        debug->EnableDebugLayer();
    }
    REQUIRE(SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))));
    if (!hardware) REQUIRE(SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))));
    REQUIRE(SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device))));
    if (debug) device.As(&complaints);
    const D3D12_COMMAND_QUEUE_DESC qd{};
    REQUIRE(SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))));
    REQUIRE(SUCCEEDED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&allocator))));
    REQUIRE(SUCCEEDED(device->CreateCommandList(0, qd.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list))));
    REQUIRE(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));
    list->Close();
}

void Gpu::Begin()
{
    REQUIRE(SUCCEEDED(allocator->Reset()) && SUCCEEDED(list->Reset(allocator.Get(), nullptr)));
}

void Gpu::Submit()
{
    REQUIRE(SUCCEEDED(list->Close()));
    ID3D12CommandList* const lists[] = { list.Get() };
    queue->ExecuteCommandLists(1, lists);
    REQUIRE(SUCCEEDED(queue->Signal(fence.Get(), ++value)));
    REQUIRE(SUCCEEDED(fence->SetEventOnCompletion(value, event)) && WaitForSingleObject(event, 20000) == WAIT_OBJECT_0);
    if (const HRESULT why = device->GetDeviceRemovedReason(); FAILED(why)) // 887A0005 and the like, or out of memory
        printf("  the device is gone: %08lx\n", (unsigned long)why);
    REQUIRE(SUCCEEDED(device->GetDeviceRemovedReason()));
    for (UINT64 i = 0; complaints && i < complaints->GetNumStoredMessages(); ++i) {
        SIZE_T bytes = 0;
        complaints->GetMessage(i, nullptr, &bytes);
        std::vector<char> room(bytes);
        auto* const m = reinterpret_cast<D3D12_MESSAGE*>(room.data());
        if (FAILED(complaints->GetMessage(i, m, &bytes)) || m->Severity > D3D12_MESSAGE_SEVERITY_WARNING) continue;
        printf("  debug layer: %s\n", m->pDescription);
        failures += m->Severity <= D3D12_MESSAGE_SEVERITY_ERROR;
    }
    if (complaints) complaints->ClearStoredMessages();
}

ComPtr<ID3D12Resource> Gpu::Buffer(
    D3D12_HEAP_TYPE heap, uint64_t bytes, D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags)
{
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heap;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = bytes;
    rd.Height = rd.DepthOrArraySize = rd.MipLevels = rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = flags;
    ComPtr<ID3D12Resource> out;
    REQUIRE(SUCCEEDED(
        device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&out))));
    return out;
}

ComPtr<ID3D12Resource> Gpu::Filled(const void* data, uint64_t bytes)
{
    const auto up = Buffer(D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
    const auto out = Buffer(D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COMMON);
    void* to = nullptr;
    REQUIRE(SUCCEEDED(up->Map(0, nullptr, &to)));
    memcpy(to, data, bytes);
    up->Unmap(0, nullptr);
    Begin();
    list->CopyBufferRegion(out.Get(), 0, up.Get(), 0, bytes);
    Submit();
    return out;
}

std::vector<uint8_t> Gpu::Bytes(ID3D12Resource* res, uint64_t bytes, D3D12_RESOURCE_STATES state)
{
    const auto back = Buffer(D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
    Begin();
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = { res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, state, D3D12_RESOURCE_STATE_COPY_SOURCE };
    list->ResourceBarrier(1, &b);
    list->CopyBufferRegion(back.Get(), 0, res, 0, bytes);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    list->ResourceBarrier(1, &b);
    Submit();
    std::vector<uint8_t> out(bytes);
    void* from = nullptr;
    REQUIRE(SUCCEEDED(back->Map(0, nullptr, &from)));
    memcpy(out.data(), from, bytes);
    back->Unmap(0, nullptr);
    return out;
}

FakeApi::FakeApi(IUnknown* of)
    : native(of)
{
    static const void* const s_table[] = { // api_object, then device
        reinterpret_cast<const void*>(+[](const FakeApi* self) { return reinterpret_cast<uint64_t>(self->native); }),
        nullptr, nullptr, reinterpret_cast<const void*>(+[](const FakeApi*) { return device_api::d3d12; })
    };
    table = s_table;
}

std::filesystem::path Scripts(
    Gpu& gpu, const char* name, std::initializer_list<std::pair<const char*, std::string_view>> files)
{
    namespace fs = std::filesystem;
    const fs::path root = fs::absolute(fs::path("build_addon/mira-test") / name);
    fs::remove_all(root);
    for (const auto& [file, text] : files) {
        std::string written(text);
        if (std::string_view(file) == "d3dx.ini") { // or the engine beeps at every warning of a script
            const size_t at = written.find("[Logging]\n");
            written.insert(at == written.npos ? 0 : at + 10,
                at == written.npos ? "[Logging]\nshow_warnings = 0\n" : "show_warnings = 0\n");
        }
        fs::create_directories((root / file).parent_path());
        std::ofstream(root / file, std::ios::binary) << written;
    }
    InitModSets();
    g_addon.d3d12_device = gpu.device.Get();
    g_addon.is_dx12 = true;
    g_addon.wwmi_dir = root.wstring();
    g_addon.cso_dir = fs::absolute("shaders_cso").wstring();
    migoto_handle = GetModuleHandleW(nullptr); // for the redirected module path
    PortApi::SetParseObserver(&BuildModSet, nullptr);
    PortApi::EnableShaderRegex(false, true);
    REQUIRE(PortApi::Load(root.c_str()));
    return root;
}

std::wstring Section(const wchar_t* ns, const wchar_t* name)
{
    wchar_t out[256] = {};
    CHECK(PortApi::ResolveSection(ns, nullptr, name, out, std::size(out)));
    return out;
}

double Frame(Gpu& gpu)
{
    const ModSetStepScope set_scope;
    ID3D12CommandQueue* const queues[] = { gpu.queue.Get() };
    GpuProgressTick(gpu.device.Get(), queues, 1);
    gpu.Begin();
    PortApi::SetFrameContext(gpu.device.Get(), gpu.list.Get(), gpu.queue.Get(), 2560, 1440, DXGI_FORMAT_UNKNOWN,
        DXGI_FORMAT_UNKNOWN, nullptr, D3D12_RESOURCE_STATE_COMMON, nullptr);
    auto t0 = std::chrono::steady_clock::now();
    MiraDx12::StepStage();
    double ms = logger::ms_since(t0);
    PortApi::PresentPre();
    t0 = std::chrono::steady_clock::now();
    MiraDx12::Step();
    ms += logger::ms_since(t0);
    PortApi::PresentPost();
    IbHash::Record(gpu.list.Get());
    t0 = std::chrono::steady_clock::now();
    MiraDx12::RecordReads(gpu.list.Get());
    ms += logger::ms_since(t0);
    gpu.Submit(); // the game would not wait
    IbHash::Submitted(gpu.fence.Get(), gpu.value);
    MiraDx12::ReadsSubmitted(gpu.fence.Get(), gpu.value);
    PortApi::SetFrameContext(gpu.device.Get(), nullptr, gpu.queue.Get(), 2560, 1440, DXGI_FORMAT_UNKNOWN,
        DXGI_FORMAT_UNKNOWN, nullptr, D3D12_RESOURCE_STATE_COMMON, nullptr);
    DrainModSets();
    ++g_frame_id;
    IbHash::DrainQueue();
    return ms;
}

void Reload(Gpu& gpu)
{
    const unsigned before = PortApi::LoadGeneration();
    PortApi::RequestReload();
    for (int i = 0; i < 20 && PortApi::LoadGeneration() == before; ++i) Frame(gpu);
    REQUIRE(PortApi::LoadGeneration() != before);
}

void Watch(ID3D12Resource* res, int* count)
{
    static constexpr GUID kGuid = { 0x52d6c1a0, 0x7b0e, 0x4b39, { 0x9a, 0x11, 0x3c, 0x60, 0x0d, 0x8e, 0x52, 0x17 } };
    Gone* const watch = new Gone(count);
    REQUIRE(SUCCEEDED(res->SetPrivateDataInterface(kGuid, watch)));
    watch->Release();
}

std::string Ask(Gpu& gpu, const Client& client, const std::string& words)
{
    std::string reply;
    std::atomic<bool> done{ false };
    std::thread asker([&] {
        reply = client.Ask(words);
        done = true;
    });
    for (int i = 0; i < 4000 && !done; ++i) {
        Frame(gpu);
        Sleep(1);
    }
    asker.join();
    return reply;
}

void TestControl();
void TestMatch();
void TestScripts();
void TestTextures();
void TestMips(bool hardware);
void TestCamera(bool hardware);
void TestStage();
void TestDance(bool hardware);
void TestMedia(bool hardware);
void TestPacks();
void TestObjects(bool play);

int main(int argc, char** argv)
{
    const std::string_view part = argc > 1 ? argv[1] : "";
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (wchar_t log[MAX_PATH]; GetEnvironmentVariableW(L"MIRA_LOG", log, MAX_PATH)) { // where the add-on's log is to go
        logger::init(log);
        logger::set_level(3);
        g_debug = true;
    }
    if (part == "control")
        TestControl();
    else if (part == "match")
        TestMatch();
    else if (part == "scripts")
        TestScripts();
    else if (part == "textures")
        TestTextures();
    else if (part == "mips")
        TestMips(argc > 2);
    else if (part == "camera")
        TestCamera(argc > 2);
    else if (part == "stage")
        TestStage();
    else if (part == "dance")
        TestDance(argc > 2);
    else if (part == "media")
        TestMedia(argc > 2);
    else if (part == "packs")
        TestPacks();
    else if (part == "objects")
        TestObjects(argc > 2);
    else
        return puts("mira.exe control | scripts | textures | mips [hardware] | match | camera [hardware] | stage | dance [hardware] | media [hardware] | packs | objects"), 2;
    printf("%.*s: %s\n", (int)part.size(), part.data(), failures ? "FAILED" : "passed");
    fflush(stdout);
    // Worker threads and engine statics of a program that was never meant to end here.
    TerminateProcess(GetCurrentProcess(), failures ? 1 : 0);
}
