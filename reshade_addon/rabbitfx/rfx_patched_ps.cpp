#include "rfx_patched_ps.h"

RfxPatchedPsStore g_patched_ps;

CodeBlob RfxPatchedPsStore::Decensored(uint64_t src_pso, uint8_t clear) const
{
    std::lock_guard l(decensor_mutex_);
    auto it = decensor_.find(ClearedKey(src_pso, clear));
    return it == decensor_.end() ? nullptr : it->second;
}

CodeBlob RfxPatchedPsStore::Rfx(uint64_t src_pso, uint8_t clear, bool matcap) const
{
    std::lock_guard l(rfx_mutex_);
    auto it = rfx_.find(ClearedKey(src_pso, clear) | ((uint64_t)matcap << 62));
    return it == rfx_.end() ? nullptr : it->second;
}

void RfxPatchedPsStore::SetDecensored(uint64_t src_pso, uint8_t clear, CodeBlob ps)
{
    std::lock_guard d(decensor_mutex_);
    decensor_[ClearedKey(src_pso, clear)] = std::move(ps);
}

void RfxPatchedPsStore::SetRfx(uint64_t key, CodeBlob ps)
{
    std::lock_guard r(rfx_mutex_);
    rfx_[key] = std::move(ps);
}

void RfxPatchedPsStore::Forget(uint64_t src_pso)
{
    {
        std::lock_guard d(decensor_mutex_);
        for (uint8_t clear = 1; clear <= 3; ++clear) decensor_.erase(ClearedKey(src_pso, clear));
    }
    std::lock_guard r(rfx_mutex_);
    for (uint8_t clear = 0; clear <= 3; ++clear)
        for (const uint64_t matcap : { 0ull, 1ull << 62 }) rfx_.erase(ClearedKey(src_pso, clear) | matcap);
}
