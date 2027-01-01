#pragma once
// A descriptor table of the game, for the parts of mira.exe that put textures into it.
#include "mira.h"
#define private public // the shadow of the descriptor heaps is written by ReShade's hooks alone
#include "../../reshade_addon/hooks/descriptor_shadow.h"
#undef private
#include "../../reshade_addon/hooks/stamp_ledger.h"
#include "../../reshade_addon/textures/mod_texture_store.h"
#include "../../reshade_addon/textures/tex_identity.h"
#include "../../reshade_addon/textures/tex_place.h"

// The game's descriptors: a view of each texture where it was created, copied into the table that draws go through.
struct Table {
    Gpu& gpu;
    ComPtr<ID3D12DescriptorHeap> views, table;
    std::vector<ComPtr<ID3D12Resource>> textures;
    UINT step;

    explicit Table(Gpu& g)
        : gpu(g),
          step(g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV))
    {
        const D3D12_DESCRIPTOR_HEAP_DESC hd{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64 };
        REQUIRE(SUCCEEDED(g.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&views))));
        REQUIRE(SUCCEEDED(g.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&table))));
    }
    D3D12_CPU_DESCRIPTOR_HANDLE At(ID3D12DescriptorHeap* heap, uint32_t slot) const
    {
        return { heap->GetCPUDescriptorHandleForHeapStart().ptr + (SIZE_T)slot * step };
    }
    ID3D12Resource* Texture(uint32_t hash)
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = rd.Height = 64;
        rd.DepthOrArraySize = rd.MipLevels = rd.SampleDesc.Count = 1;
        rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        ComPtr<ID3D12Resource> res;
        REQUIRE(SUCCEEDED(gpu.device->CreateCommittedResource(
            &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&res))));
        const uint64_t handle = reinterpret_cast<uint64_t>(res.Get());
        g_tex_identity.Insert(handle, { 64, 64, (uint32_t)rd.Format, 1, 1, true });
        g_tex_identity.SetHash(handle, hash);
        textures.push_back(res);
        return res.Get();
    }
    // As DescriptorShadow::ViewCreated and DescriptorsWritten.
    void Write(uint32_t slot, ID3D12Resource* res)
    {
        gpu.device->CreateShaderResourceView(res, nullptr, At(views.Get(), slot));
        gpu.device->CopyDescriptorsSimple(
            1, At(table.Get(), slot), At(views.Get(), slot), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const uint64_t view = At(views.Get(), slot).ptr;
        const uint64_t heap = reinterpret_cast<uint64_t>(table.Get());
        g_descriptors.views_.init(gpu.device.Get());
        g_descriptors.views_.put(view, { 0, res, 0, true, 0, view });
        FlatHeapMap::set_at(FlatHeapMap::at(g_descriptors.heaps_.enter(heap), slot), view,
            g_descriptors.views_.current_seq(), g_frame_id, 1, nullptr);
        const ModSetStepScope set_scope;
        g_tex_place.Swap(gpu.device.Get(), heap, slot, res);
    }
    bool Same(D3D12_CPU_DESCRIPTOR_HANDLE a, D3D12_CPU_DESCRIPTOR_HANDLE b) const
    {
        return !memcmp(reinterpret_cast<const void*>(a.ptr), reinterpret_cast<const void*>(b.ptr), step);
    }
    bool Game(uint32_t slot) const { return Same(At(table.Get(), slot), At(views.Get(), slot)); }
    bool Holds(uint32_t slot, int index) const // the mod texture with this place in the store
    {
        ModTextureStore::Entry e;
        return g_mod_textures.EntryAt(index, &e) && Same(At(table.Get(), slot), e.srv);
    }
    bool Mod(uint32_t slot) const
    {
        return Holds(slot, 0);
    }
};
