#include "globals.h"
#include "HackerContext.h"
#include "HackerDevice.h"
#include "HackerInputLayout.h"
#include "dx12_input_layout.h"
#include "dx12_pipeline.h"
#include "dx12_wrap.h"
#include "port_api_internal.h"
#include "store_readback.h"
#include "../core/log.h"
#include <set>
#include <utility>

void HackerContext::Bind3DMigotoResources()
{
    if (!mHackerDevice || !mHackerDevice->mIniResourceView || G->IniParamsReg < 0) return;
    ID3D11DeviceContext1* ctx = GetPassThroughOrigContext1();
    if (!ctx) return;
    ID3D11ShaderResourceView* srv = mHackerDevice->mIniResourceView;
    const UINT slot = (UINT)G->IniParamsReg;
    ctx->VSSetShaderResources(slot, 1, &srv);
    ctx->HSSetShaderResources(slot, 1, &srv);
    ctx->DSSetShaderResources(slot, 1, &srv);
    ctx->GSSetShaderResources(slot, 1, &srv);
    ctx->PSSetShaderResources(slot, 1, &srv);
    ctx->CSSetShaderResources(slot, 1, &srv);
    logger::write("PORT: IniParams bound at t%u on all six stages (view %p)", slot, (void*)srv);
}

const HackerContext::ShaderRecord* HackerContext::FindShaderRecord(ID3D11DeviceChild* shader)
{
    auto& record = *reinterpret_cast<ShaderRecord*>(shader);
    const unsigned generation = G->shader_maps_generation.load(std::memory_order_relaxed);
    if (record.generation == generation) return &record;
    record.generation = generation;
    const auto section = G->mShaderOverrideMap.find(record.hash);
    record.shader_override = section == G->mShaderOverrideMap.end() ? nullptr : &section->second;
    const auto bindings = G->mShaderBindingsCache.find(record.hash);
    record.bindings = bindings == G->mShaderBindingsCache.end() ? nullptr : &bindings->second;
    return &record;
}

void HackerContext::FindTextureOverrides(
    ID3D11Resource* resource, TextureOverrideMatches* matches, DrawCallInfo* call_info)
{
    ResourceRecord& record = resource_records[AddressHash()(resource) % std::size(resource_records)];
    const unsigned generation = ResourceGeneration(resource).load(std::memory_order_relaxed);
    if (record.resource != resource || record.generation != generation) {
        const auto known = G->mResources.find(resource);
        record = { resource, generation, known == G->mResources.end() ? nullptr : &known->second };
    }
    if (!record.info) return;
    if (texture_override_candidates_current(*record.info))
        filter_texture_override_candidates(record.info->texture_override_candidates, matches, call_info);
    else
        find_texture_overrides_for_resource(resource, matches, call_info);
}

unsigned HackerContext::GetCallNumber() const
{
    return PortApi::CallNumber();
}

ID3D11Buffer* HackerContext::GetReadbackBuffer(UINT size)
{
    return MigotoPort::g_store_readback.Token(size);
}

HRESULT HackerContext::ComputeDHash(ID3D11Texture2D* texture, UINT mipLevel, DXGI_FORMAT srvFormat, uint64_t& outHash)
{
    outHash = 0;
    MigotoPort::WrapResource* w = MigotoPort::AsWrapResource(texture);
    if (!w || !w->dx12) return E_INVALIDARG;
    const bool known = PortApi::TextureDHash(w->dx12, mipLevel, (unsigned)srvFormat, &outHash);
#ifdef WWMI_DEBUG
    static std::set<std::pair<ID3D12Resource*, uint64_t>> seen;
    if (seen.insert({ w->dx12, outHash }).second)
        logger::report("A23 FILTER: dHash of res=%p mip %u view fmt %u asked by a [Filter]: %016llx%s", (void*)w->dx12,
            mipLevel, (unsigned)srvFormat, (unsigned long long)outHash, known ? "" : " (none kept)");
#endif
    return known ? S_OK : E_FAIL;
}

void HackerContext::InitIniParams()
{
    if (!G->iniParams.empty()) memset(G->iniParams.data(), 0, sizeof(DirectX::XMFLOAT4) * G->iniParams.size());
    Bind3DMigotoResources();
    PortApi::UploadIniParams();
    // ReloadConfig can compact d3dx_user.ini immediately after this returns. Restore the user's
    // values here, before the engine can save the defaults over them or run the new post list.
    PortApi::RunConstants();
}

void HackerContext::DeferInputLayoutOverride(HackerInputLayout* pInputLayout)
{
    if (mOverrideInputLayout) mOverrideInputLayout->Release();
    mOverrideInputLayout = pInputLayout;
}

void HackerContext::OverrideInputLayout()
{
    if (!mOverrideInputLayout) return;
    MigotoPort::State().layout_override = { mDrawPipeline, mOverrideInputLayout->GetElements(),
        mOverrideInputLayout->GetElementCount() };
}

void HackerContext::RestoreInputLayout()
{
    if (mOverrideInputLayout) mOverrideInputLayout->Release();
    mOverrideInputLayout = nullptr;
    MigotoPort::State().layout_override = {};
}

void STDMETHODCALLTYPE HackerContext::IAGetInputLayout(ID3D11InputLayout** ppInputLayout)
{
    if (!ppInputLayout) return;
    if (mOverrideInputLayout) {
        mOverrideInputLayout->AddRef();
        *ppInputLayout = mOverrideInputLayout;
        return;
    }
    *ppInputLayout = MigotoPort::HackerInputLayoutOf(mDrawPipeline);
}

HRESULT STDMETHODCALLTYPE HackerDevice::CreateCustomInputLayout(const D3D11_INPUT_ELEMENT_DESC* pInputElementDescs,
    UINT NumElements, const void* /*pShaderBytecodeWithInputSignature*/, SIZE_T /*BytecodeLength*/,
    ID3D11InputLayout** ppInputLayout)
{
    if (!ppInputLayout) return E_INVALIDARG;
    *ppInputLayout = MigotoPort::NewHackerInputLayout(pInputElementDescs, NumElements);
    return *ppInputLayout ? S_OK : E_FAIL;
}
