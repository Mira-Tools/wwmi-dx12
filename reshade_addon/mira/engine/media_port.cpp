// See media_port.h. Mira/MediaScript.cpp is part of this file: its UpdateMediaResource shows a picture, which is done
// by MediaFrame here and not by whoever binds the video.
#include "Mira/MediaScript.h"
#define UpdateMediaResource ShowPicture
#include "Mira/MediaScript.cpp"
#undef UpdateMediaResource

#include "media_port.h"
#include "Mira/KnownCast.h"
#include "HackerContext.h"
#include "HackerDevice.h"
#include "../../core/gpu_progress.h"
#include "../../migoto/dx12_bridge.h"
#include "../../migoto/dx12_pipeline.h"
#include "../../migoto/dx12_wrap.h"
#include "../../migoto/frame_analysis_engine.h"
#include "../../migoto/port_api.h"
#include "../../migoto/port_api_internal.h"
#include <d3d12.h>
#include <dxgi1_4.h>

namespace MiraPort {
namespace {
using Mira::ComPtr;
constexpr uint64_t kLooked = 250; // milliseconds after which a video that no draw had stands still
constexpr uint64_t kUnseen = 3000; // ... and after which its decoder and its memory go, as on Direct3D 11

ComPtr<ID3D12Resource> Buffer(
    D3D12_HEAP_TYPE heap, uint64_t bytes, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE)
{
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heap;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = bytes;
    rd.Height = rd.SampleDesc.Count = 1;
    rd.DepthOrArraySize = rd.MipLevels = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = flags;
    ComPtr<ID3D12Resource> out;
    MigotoPort::GetDx12Bridge().device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
        heap == D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(&out));
    return out;
}

void Barrier(ID3D12GraphicsCommandList* cl, ID3D12Resource* res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Transition = { res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to };
    cl->ResourceBarrier(1, &b);
}
void Written(ID3D12GraphicsCommandList* cl, ID3D12Resource* res)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = res;
    cl->ResourceBarrier(1, &b);
}
// Gives it up once the card is done with all it was told so far.
void Retire(ComPtr<ID3D12Resource>& res)
{
    if (res) MigotoPort::RetireDx12Resource(res.Detach());
}

D3D12_TEXTURE_COPY_LOCATION Level(ID3D12Resource* texture, UINT level)
{
    D3D12_TEXTURE_COPY_LOCATION at{};
    at.pResource = texture;
    at.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    at.SubresourceIndex = level;
    return at;
}
D3D12_TEXTURE_COPY_LOCATION Rows(ID3D12Resource* buffer, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& layout)
{
    D3D12_TEXTURE_COPY_LOCATION at{};
    at.pResource = buffer;
    at.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    at.PlacedFootprint = layout;
    return at;
}

// The smaller levels of a picture, each worked out from the one above it in a buffer and then copied: no view of a
// texture in an sRGB format can be written by a compute shader.
class Mips {
public:
    static bool Ready() // not without its shader, which comes in a file
    {
        static const bool s_made = MakePipeline(MigotoPort::GetDx12Bridge().device);
        return s_made;
    }
    bool Make(ID3D12Resource* texture, bool srgb)
    {
        ID3D12Device* const device = MigotoPort::GetDx12Bridge().device;
        const D3D12_RESOURCE_DESC rd = texture->GetDesc();
        layouts_.resize(rd.MipLevels);
        uint64_t bytes = 0;
        device->GetCopyableFootprints(&rd, 0, rd.MipLevels, 0, layouts_.data(), nullptr, nullptr, &bytes);
        srgb_ = srgb;
        levels_ = Buffer(D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        return levels_ != nullptr;
    }
    void Record(ID3D12GraphicsCommandList* cl, ID3D12Resource* texture, const D3D12_TEXTURE_COPY_LOCATION& picture)
    {
        if (picture.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) { // the same rows
            const D3D12_SUBRESOURCE_FOOTPRINT& f = picture.PlacedFootprint.Footprint;
            cl->CopyBufferRegion(levels_.Get(), 0, picture.pResource, picture.PlacedFootprint.Offset,
                (uint64_t)f.RowPitch * (f.Height - 1) + f.Width * 4ull);
        } else {
            const D3D12_TEXTURE_COPY_LOCATION first = Rows(levels_.Get(), layouts_[0]);
            cl->CopyTextureRegion(&first, 0, 0, 0, &picture, nullptr);
        }
        Barrier(cl, levels_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cl->SetComputeRootSignature(root_.Get());
        cl->SetPipelineState(pso_.Get());
        cl->SetComputeRootUnorderedAccessView(1, levels_->GetGPUVirtualAddress());
        for (size_t i = 1; i < layouts_.size(); ++i) {
            const auto& from = layouts_[i - 1];
            const auto& to = layouts_[i];
            const UINT constants[] = { (UINT)from.Offset, from.Footprint.RowPitch, from.Footprint.Width,
                from.Footprint.Height, (UINT)to.Offset, to.Footprint.RowPitch, to.Footprint.Width, to.Footprint.Height,
                srgb_ };
            cl->SetComputeRoot32BitConstants(0, (UINT)std::size(constants), constants, 0);
            cl->Dispatch((to.Footprint.Width + 7) / 8, (to.Footprint.Height + 7) / 8, 1);
            Written(cl, levels_.Get());
        }
        Barrier(cl, levels_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        for (UINT i = 1; i < layouts_.size(); ++i) {
            const D3D12_TEXTURE_COPY_LOCATION from = Rows(levels_.Get(), layouts_[i]);
            const D3D12_TEXTURE_COPY_LOCATION to = Level(texture, i);
            cl->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        }
        // A buffer is back in COMMON when the list is done.
    }
    explicit operator bool() const { return levels_ != nullptr; }
    void Drop() { Retire(levels_); }

private:
    static bool MakePipeline(ID3D12Device* device)
    {
        const std::vector<char> code = MiraDx12::VideoMipsShader();
        D3D12_ROOT_PARAMETER rp[2]{};
        rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        rp[0].Constants.Num32BitValues = 9;
        rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        const D3D12_ROOT_SIGNATURE_DESC rsd{ 2, rp };
        ComPtr<ID3DBlob> blob;
        ComPtr<ID3DBlob> error;
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.CS = { code.data(), code.size() };
        if (code.empty() || FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)) ||
            FAILED(device->CreateRootSignature(
                0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root_))))
            return false;
        pd.pRootSignature = root_.Get();
        return SUCCEEDED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso_)));
    }
    static inline ComPtr<ID3D12RootSignature> root_;
    static inline ComPtr<ID3D12PipelineState> pso_;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> layouts_;
    ComPtr<ID3D12Resource> levels_;
    bool srgb_ = false;
};

// Shows a video in a texture of the engine's own device, which is what scripts bind and what the add-on puts into the
// game's descriptor heaps. Pictures come through memory, or from the device the card decodes with: Direct3D 12 opens
// what that one shares. Used by MediaFrame alone.
class Surface final : public Mira::VideoSurface {
public:
    Surface(ID3D11Device* device, const Mira::SurfaceOptions& look)
        : device_(device),
          look_(look)
    {}
    ~Surface() override
    {
        Rest();
        mips_.Drop();
    }
    ID3D11Resource* Texture() const override { return texture_.Get(); }
    ID3D11ShaderResourceView* View() const override { return view_.Get(); }

    bool Upload(const Mira::VideoPicture& picture) override
    {
        if (!Ensure(picture.width, picture.height)) return false;
        Memory* to = nullptr;
        for (Memory& m : memory_)
            if (GpuPassed(m.stamp) && (!to || (!to->buffer && m.buffer))) to = &m;
        if (!to) return true; // the card is behind with all of them: this one is passed over
        if (!to->buffer) {
            const D3D12_RESOURCE_DESC rd = Dx12()->GetDesc();
            const D3D12_RANGE none{ 0, 0 };
            uint64_t bytes = 0;
            MigotoPort::GetDx12Bridge().device->GetCopyableFootprints(
                &rd, 0, 1, 0, &layout_, nullptr, nullptr, &bytes);
            to->buffer = Buffer(D3D12_HEAP_TYPE_UPLOAD, bytes);
            if (!to->buffer || FAILED(to->buffer->Map(0, &none, reinterpret_cast<void**>(&to->rows)))) {
                to->buffer.Reset();
                return false;
            }
        }
        for (uint32_t y = 0; y < picture.height; ++y)
            memcpy(to->rows + (size_t)y * layout_.Footprint.RowPitch, picture.rows + (size_t)y * picture.pitch,
                picture.width * 4ull);
        Record(Rows(to->buffer.Get(), layout_));
        to->stamp = GpuStamp();
        return true;
    }

    ComPtr<IDXGIAdapter> Adapter() override
    {
        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter> adapter;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
            factory->EnumAdapterByLuid(
                MigotoPort::GetDx12Bridge().device->GetAdapterLuid(), IID_PPV_ARGS(&adapter));
        return adapter;
    }
    bool Copy(const Mira::SharedPicture& picture) override
    {
        Opened& from = opened_[picture.place];
        if (from.id != picture.id) {
            Retire(from.texture);
            from = {};
            if (FAILED(MigotoPort::GetDx12Bridge().device->OpenSharedHandle(
                    picture.texture, IID_PPV_ARGS(&from.texture))))
                return false;
            from.id = picture.id;
        }
        if (!Ensure(picture.width, picture.height)) return false;
        Record(Level(from.texture.Get(), 0)); // shared textures need no state
        from.stamp = GpuStamp();
        return true;
    }
    bool Copied(uint32_t place) override { return GpuPassed(opened_[place].stamp); }

    // The decoder is gone: what it filled goes too, and the last picture stays.
    void Rest()
    {
        for (Memory& m : memory_) {
            Retire(m.buffer);
            m = {};
        }
        for (Opened& o : opened_) {
            Retire(o.texture);
            o = {};
        }
    }

private:
    struct Memory {
        ComPtr<ID3D12Resource> buffer;
        uint8_t* rows = nullptr;
        uint64_t stamp = 0;
    };
    struct Opened {
        ComPtr<ID3D12Resource> texture;
        uint64_t id = 0;
        uint64_t stamp = 0;
    };

    ID3D12Resource* Dx12() const { return MigotoPort::AsWrapResource(texture_.Get())->dx12; }

    bool Ensure(uint32_t width, uint32_t height)
    {
        if (!MigotoPort::GetDx12Bridge().cl) return false;
        if (texture_ && width_ == width && height_ == height) return true;
        view_.Reset();
        texture_.Reset();
        mips_.Drop();
        for (Memory& m : memory_) {
            Retire(m.buffer);
            m = {};
        }
        UINT levels = 1;
        if (!look_.mips && Mips::Ready())
            for (uint32_t side = (std::max)(width, height); side > 1; side /= 2) ++levels;
        D3D11_TEXTURE2D_DESC desc{ width, height, levels, 1,
            look_.srgb ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB : DXGI_FORMAT_B8G8R8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT,
            D3D11_BIND_SHADER_RESOURCE | (look_.bind_flags & D3D11_BIND_RENDER_TARGET) };
        if (FAILED(device_->CreateTexture2D(&desc, nullptr, &texture_))) return false;
        if (FAILED(device_->CreateShaderResourceView(texture_.Get(), nullptr, &view_)) ||
            (levels > 1 && !mips_.Make(Dx12(), look_.srgb))) {
            view_.Reset();
            texture_.Reset();
            return false;
        }
        width_ = width;
        height_ = height;
        return true;
    }
    void Record(const D3D12_TEXTURE_COPY_LOCATION& picture)
    {
        ID3D12GraphicsCommandList* const cl = MigotoPort::GetDx12Bridge().cl;
        MigotoPort::TransitionResource(cl, texture_.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
        const D3D12_TEXTURE_COPY_LOCATION to = Level(Dx12(), 0);
        cl->CopyTextureRegion(&to, 0, 0, 0, &picture, nullptr);
        if (mips_) mips_.Record(cl, Dx12(), picture);
        MigotoPort::TransitionResource(cl, texture_.Get(), D3D12_RESOURCE_STATE_COMMON);
    }

    const ComPtr<ID3D11Device> device_;
    const Mira::SurfaceOptions look_;
    ComPtr<ID3D11Texture2D> texture_;
    ComPtr<ID3D11ShaderResourceView> view_;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    Memory memory_[3];
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout_{};
    Opened opened_[2];
    Mips mips_;
};

std::unique_ptr<Mira::VideoSurface> MakeSurface(ID3D11Device* device, const Mira::SurfaceOptions& look)
{
    return std::make_unique<Surface>(device, look);
}

HRESULT MakeDecoder(IDXGIAdapter* adapter, ID3D11Device** device)
{
    static constexpr D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    return D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
        D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, (UINT)std::size(levels),
        D3D11_SDK_VERSION, device, nullptr, nullptr);
}

const bool g_installed = [] {
    Mira::create_video_surface = MakeSurface;
    Mira::create_video_device = MakeDecoder;
    return true;
}();

struct Watched {
    Mira::ScriptVideo* video;
    CustomResource* resource; // that asked first; the elements of a pool share a video
    uint64_t looked = 0; // when something bound or drew it last
    bool placed = false; // `this =` puts it into slots of the game, where nothing asks for it again
};
std::vector<Watched> g_watched;
unsigned g_watched_gen = 0; // of the scripts they are from

void Close(Mira::ScriptVideo& video)
{
    video.player.Close();
    if (video.surface) static_cast<Surface*>(video.surface.get())->Rest();
}
} // namespace

// Any list that comes to bind a video. What it gets is the picture of the last frame.
static void Ask(CommandListState* state, Mira::ScriptVideo& video, CustomResource* resource)
{
    if (g_watched_gen != PortApi::LoadGeneration()) {
        g_watched.clear();
        g_watched_gen = PortApi::LoadGeneration();
    }
    auto w = std::ranges::find(g_watched, &video, &Watched::video);
    if (w == g_watched.end()) w = g_watched.insert(w, { &video, resource });
    w->looked = GetTickCount64();
    w->placed |= state->resource != nullptr;
}

void MediaFrame()
{
    if (!Mira::media_in_use.load(std::memory_order_relaxed)) return;
    if (g_watched_gen != PortApi::LoadGeneration()) g_watched.clear();
    for (Watched& w : g_watched) {
        Mira::ScriptVideo& video = *w.video;
        const uint64_t now = GetTickCount64();
        if (w.placed) {
            ID3D11Resource* const texture = video.surface ? video.surface->Texture() : nullptr;
            // The slots that are to have it are looked at again once there is a texture, and only then.
            w.looked = texture
                ? (std::max)(w.looked, MiraDx12::LastDrawn(MigotoPort::AsWrapResource(texture)->dx12))
                : now;
        }
        if (now - w.looked <= kLooked) {
            CommandListState state;
            state.mHackerDevice = &PortApi::g_dev;
            state.mHackerContext = &PortApi::g_ctx;
            state.mOrigDevice1 = PortApi::g_dev.GetPassThroughOrigDevice1();
            state.mOrigContext1 = PortApi::g_ctx.GetPassThroughOrigContext1();
            state.slot_cache = &PortApi::g_ctx.mSlotCache;
            video.frame = G->frame_no - 1;
            Mira::ShowPicture(&state, w.resource);
        } else if (now - w.looked > kUnseen && video.player.Open()) {
            Close(video);
        }
        // The module lets go of the texture as well, which a slot of the game's may hold.
        video.shown = w.placed ? now : w.looked;
    }
    Mira::MediaFrame();
}

bool Sounds(const CommandListCommand* command)
{
    if (known_cast<const Mira::NativeSoundCommand*>(command)) return true;
    const auto* const sound = known_cast<const Mira::SoundCommand*>(command);
    return sound && sound->verb != Mira::SoundCommand::Verb::Position;
}

void MediaPause()
{
    if (!Mira::media_in_use.load(std::memory_order_relaxed)) return;
    const PortApi::EngineScope engine;
    Mira::AudioFrame(false);
    if (g_watched_gen == PortApi::LoadGeneration())
        for (Watched& w : g_watched) Close(*w.video);
}

} // namespace MiraPort

void Mira::UpdateMediaResource(CommandListState* state, CustomResource* resource)
{
    ScriptVideo* const video = resource->media->video.get();
    if (!video || !video_settings.enabled) return;
    MiraPort::Ask(state, *video, resource);
    video->frame = G->frame_no; // shown already
    const ULONGLONG shown = video->shown;
    ShowPicture(state, resource); // so this only hands out the texture
    video->shown = shown;
}
