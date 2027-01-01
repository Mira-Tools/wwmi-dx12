// Videos and sounds of scripts in the add-on: put into a slot of the game's as a texture of the game is replaced,
// bound by a list, left alone and looked at again. The sound goes nowhere.
#include "mira_table.h"
#include "../../reshade_addon/mira/engine/media_port.h"
#include "Mira/Audio.h"
#include <chrono>
#include <cmath>
#include <functional>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")

namespace {
constexpr uint32_t kWidth = 640, kHeight = 360;

// Ninety pictures at thirty a second, each with its number in eight blocks.
bool MakeVideo(const std::filesystem::path& path)
{
    ComPtr<IMFSinkWriter> writer;
    ComPtr<IMFMediaType> types[2]; // of the file, and of what is written
    DWORD stream = 0;
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_FULL)) ||
        FAILED(MFCreateSinkWriterFromURL(path.c_str(), nullptr, nullptr, &writer)))
        return false;
    for (int i = 0; i < 2; ++i) {
        MFCreateMediaType(&types[i]);
        types[i]->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        types[i]->SetGUID(MF_MT_SUBTYPE, i ? MFVideoFormat_NV12 : MFVideoFormat_H264);
        types[i]->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        types[i]->SetUINT32(MF_MT_AVG_BITRATE, 4000000);
        MFSetAttributeSize(types[i].Get(), MF_MT_FRAME_SIZE, kWidth, kHeight);
        MFSetAttributeRatio(types[i].Get(), MF_MT_FRAME_RATE, 30, 1);
        MFSetAttributeRatio(types[i].Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    }
    if (FAILED(writer->AddStream(types[0].Get(), &stream)) ||
        FAILED(writer->SetInputMediaType(stream, types[1].Get(), nullptr)) || FAILED(writer->BeginWriting()))
        return false;
    for (int i = 0; i < 90; ++i) {
        constexpr uint32_t luma = kWidth * kHeight;
        ComPtr<IMFMediaBuffer> buffer;
        ComPtr<IMFSample> sample;
        BYTE* data = nullptr;
        MFCreateMemoryBuffer(luma * 3 / 2, &buffer);
        buffer->Lock(&data, nullptr, nullptr);
        for (uint32_t at = 0; at < luma; ++at) data[at] = i >> (at % kWidth * 8 / kWidth) & 1 ? 235 : 16;
        memset(data + luma, 128, luma / 2);
        buffer->Unlock();
        buffer->SetCurrentLength(luma * 3 / 2);
        MFCreateSample(&sample);
        sample->AddBuffer(buffer.Get());
        sample->SetSampleTime(LONGLONG(i) * 10000000 / 30);
        sample->SetSampleDuration(10000000 / 30);
        if (FAILED(writer->WriteSample(stream, sample.Get()))) return false;
    }
    return SUCCEEDED(writer->Finalize());
}

std::string Silence()
{
    const uint32_t size = 48000 * 2 * 60, riff = size + 36, sixteen = 16, rate = 48000, bytes = rate * 2;
    const uint16_t one = 1, two = 2, bits = 16;
    std::string out;
    const auto put = [&](const void* v, size_t n) { out.append(static_cast<const char*>(v), n); };
    put("RIFF", 4), put(&riff, 4), put("WAVEfmt ", 8), put(&sixteen, 4), put(&one, 2), put(&one, 2), put(&rate, 4);
    put(&bytes, 4), put(&two, 2), put(&bits, 2), put("data", 4), put(&size, 4);
    out.resize(out.size() + size);
    return out;
}

// Nobody has the file open.
bool Free(const std::filesystem::path& path)
{
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    return file != INVALID_HANDLE_VALUE;
}

// The number in the picture a texture has at one of its levels, -1 when the blocks are neither black nor white.
int Number(Gpu& gpu, ID3D12Resource* texture, UINT level = 0)
{
    if (!texture) return -2;
    const D3D12_RESOURCE_DESC rd = texture->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
    uint64_t bytes = 0;
    gpu.device->GetCopyableFootprints(&rd, level, 1, 0, &layout, nullptr, nullptr, &bytes);
    const auto back = gpu.Buffer(D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
    gpu.Begin();
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = { texture, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_COPY_SOURCE };
    gpu.list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION to{ back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
    to.PlacedFootprint = layout;
    D3D12_TEXTURE_COPY_LOCATION from{ texture, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
    from.SubresourceIndex = level;
    gpu.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    gpu.list->ResourceBarrier(1, &b);
    gpu.Submit();
    const uint8_t* rows = nullptr;
    REQUIRE(SUCCEEDED(back->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint8_t**>(&rows)))));
    int number = 0;
    for (UINT bit = 0; bit < 8 && number >= 0; ++bit) {
        const UINT x = (2 * bit + 1) * layout.Footprint.Width / 16;
        const uint8_t green = rows[layout.Footprint.RowPitch * (layout.Footprint.Height / 2) + x * 4 + 1];
        number = green > 200 ? number | 1 << bit : green < 55 ? number : -1;
    }
    back->Unmap(0, nullptr);
    return number;
}
} // namespace

void TestMedia(bool hardware)
{
    REQUIRE(SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)));
    const auto video = std::filesystem::absolute("build_addon/mira-test/screen.mp4");
    REQUIRE(std::filesystem::exists(video) || MakeVideo(video));
    Gpu gpu(hardware);
    Mira::UseAudioDevice(false);
    const auto root = Scripts(gpu, "media",
        { { "d3dx.ini", R"([Logging]
log_level = info
[System]
check_foreground_window = 0
config_initialization_delay = 0
[Include]
include = Mods\mod.ini
)" },
            { "Mods/mod.ini", R"(namespace = mod
[Constants]
global $clock = 0.51
global $bind = 0
global $play = 0
global $heard = -1
[ResourceScreen]
type = Video
filename = ..\..\screen.mp4
loop = 1
time = $clock
[ResourceBound]
type = Video
filename = ..\..\screen.mp4
loop = 1
time = $clock
mips = 0
[ResourceVoice]
type = Audio
filename = silence.wav
[NativeSoundChime]
file = silence.wav
duck_music = on
[TextureOverrideScreen]
hash = 55556666
this = ResourceScreen
[Present]
if $bind
  ps-t5 = ResourceBound
endif
if $play == 1
  $play = 0
  sound_play = ResourceVoice, 0.5, 1, 20
  sound.play = NativeSoundChime
endif
sound_position = $heard, ResourceVoice
)" },
            { "Mods/silence.wav", Silence() } });
    FakeApi fake(gpu.device.Get());
    g_mod_textures.Init(fake.Device());
    g_mod_textures.LoadTextureOverrides();
    PortApi::SetRedrawInputs(true);
    const auto texture = [](const wchar_t* name) { return PortApi::FindCustomResource(name); };
    const auto set = [](const wchar_t* name, float value) { PortApi::SetVarNs(L"mod", name, value); };
    const wchar_t* const screen = L"resource\\mod\\screen";
    const wchar_t* const bound = L"resource\\mod\\bound";
    bool draws = true; // the game has the slot's texture in its frames
    const auto frame = [&] {
        {
            const ModSetStepScope set_scope; // as ModTexturesLoad::Tick
            const size_t described = g_mod_textures.Resources().size();
            g_mod_textures.SubstantiateWclResources();
            if (g_mod_textures.Resources().size() > described) g_tex_place.RetryMissed("new mod textures described");
        }
        if (draws) g_mod_textures.TouchRes(texture(screen)); // as the copies of its descriptor do
        Frame(gpu);
        Sleep(2);
    };
    const auto until = [&](int ms, const std::function<bool()>& done) {
        for (const auto end = GetTickCount64() + (uint64_t)ms; GetTickCount64() < end;) {
            frame();
            if (done()) return true;
        }
        return false;
    };

    // Sections alone open nothing.
    for (int i = 0; i < 20; ++i) frame();
    CHECK(!texture(screen) && !texture(bound) && Free(video));

    Table table(gpu);
    ID3D12Resource* const replaced = table.Texture(0x55556666);
    table.Write(3, replaced);
    CHECK(table.Game(3)); // there is no picture yet
    CHECK(until(20000, [&] { return Number(gpu, texture(screen)) == 15; }));
    frame(); // it is described in the next one
    CHECK(table.Holds(3, g_mod_textures.IndexOf(texture(screen))));
    for (const int number : { 45, 75, 6, 27 }) {
        set(L"clock", number / 30.f + 0.01f);
        const bool came = until(5000, [&] { return Number(gpu, texture(screen)) == number; });
        if (!came) printf("  %d instead of %d\n", Number(gpu, texture(screen)), number);
        CHECK(came);
    }

    // Out of sight the decoder goes. The slot keeps the texture, or nobody would hear when it is drawn again.
    ID3D12Resource* const kept = texture(screen);
    CHECK(!Free(video));
    draws = false;
    until(500, [] { return false; }); // it stands still
    set(L"clock", 1.51f);
    CHECK(until(9000, [&] { return Free(video); }));
    for (int i = 0; i < 20; ++i) frame();
    CHECK(texture(screen) == kept && Number(gpu, kept) == 27 && table.Holds(3, g_mod_textures.IndexOf(kept)));
    draws = true;
    CHECK(until(5000, [&] { return Number(gpu, texture(screen)) == 45; }) && texture(screen) == kept);
    MiraDx12::Pause(); // the add-on switched off, and on again
    set(L"clock", 2.01f);
    CHECK(until(5000, [&] { return Number(gpu, texture(screen)) == 60; }) && texture(screen) == kept);

    // Bound by a list, with all its levels. What nothing binds any more is gone after three seconds.
    set(L"bind", 1);
    CHECK(until(10000, [&] { return Number(gpu, texture(bound)) == 60; }));
    if (ID3D12Resource* const all = texture(bound)) {
        CHECK(all->GetDesc().MipLevels == 10);
        for (const UINT level : { 1u, 3u, 5u }) CHECK(Number(gpu, all, level) == 60);
    }
    set(L"bind", 0);
    CHECK(until(9000, [&] { return !texture(bound); }));

    // The sound, and a redraw for a generated frame, which is not to start it again.
    set(L"play", 1);
    const auto heard = [] { return PortApi::GetVarNs(L"mod", L"heard", -2.f); };
    CHECK(until(3000, [&] { return heard() > 20.3f; }));
    set(L"play", 1);
    Frame(gpu);
    Sleep(300);
    gpu.Begin();
    PortApi::SetFrameContext(gpu.device.Get(), gpu.list.Get(), gpu.queue.Get(), 2560, 1440, DXGI_FORMAT_UNKNOWN,
        DXGI_FORMAT_UNKNOWN, nullptr, D3D12_RESOURCE_STATE_COMMON, nullptr);
    PortApi::PresentRedraw(); // with $play as the step found it
    gpu.Submit();
    Frame(gpu);
    printf("  a sound that began at 20.00 is at %.2f after 0.3 s and a redraw\n", heard());
    CHECK(heard() > 20.2f);

    // What a frame pays for a video: nothing new to show, and a new picture.
    double idle = 0, fresh = 0;
    int pictures = 0;
    for (int i = 0; i < 90; ++i) {
        set(L"clock", 1.f + i / 60.f);
        g_mod_textures.TouchRes(kept);
        gpu.Begin();
        PortApi::SetFrameContext(gpu.device.Get(), gpu.list.Get(), gpu.queue.Get(), 2560, 1440, DXGI_FORMAT_UNKNOWN,
            DXGI_FORMAT_UNKNOWN, nullptr, D3D12_RESOURCE_STATE_COMMON, nullptr);
        {
            const PortApi::EngineScope engine;
            const auto t0 = std::chrono::steady_clock::now();
            MiraPort::MediaFrame();
            const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
            (i & 1 ? idle : fresh) += us;
            pictures += i & 1;
        }
        gpu.Submit();
        Frame(gpu);
        Sleep(8);
    }
    printf("  %s: %.0f us a frame, %.0f us one with a new picture of %ux%u\n",
        hardware ? "graphics card" : "software adapter", idle / pictures, fresh / (90 - pictures), kWidth, kHeight);

    // A reload closes what is open, and what is placed after it opens again.
    PortApi::RequestReload();
    draws = false;
    CHECK(until(5000, [&] { return Free(video); }) && !texture(screen));
    table.Write(3, replaced);
    draws = true;
    CHECK(until(8000, [&] { return Number(gpu, texture(screen)) == 15; }) && !Free(video));
    PortApi::RequestReload();
    draws = false;
    CHECK(until(5000, [&] { return Free(video); }));
    std::ifstream in(root / "d3d11_log.txt", std::ios::binary);
    const std::string log{ std::istreambuf_iterator<char>(in), {} };
    const auto line = log.find("Mira video: ");
    printf("  %s\n", line == log.npos ? "nothing about a video in the log"
                                      : log.substr(line, log.find('\n', line) - line).c_str());
    if (hardware) CHECK(log.find("decoded by the card") != log.npos);
    MiraDx12::Shutdown();
}
