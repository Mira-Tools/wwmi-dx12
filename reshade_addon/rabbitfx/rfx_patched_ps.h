#pragma once
#include "pso_clone.h"
#include <cstdint>
#include <mutex>
#include <unordered_map>

// A source PSO's patched pixel shaders once their variants have settled: the decensored one, and the
// RabbitFX-patched one with and without the decensor, each for what it is `clear`ed of (ClearBits). The blend and
// input-layout variants swap them in.
// Of a pipeline and what it is cleared of: bit 60 for the decensor, bit 56 for the fade.
inline uint64_t ClearedKey(uint64_t src_pso, uint8_t clear)
{
    return src_pso | ((uint64_t)(clear & 1) << 60) | ((uint64_t)(clear >> 1) << 56);
}

class RfxPatchedPsStore {
public:
    CodeBlob Decensored(uint64_t src_pso, uint8_t clear) const;
    CodeBlob Rfx(uint64_t src_pso, uint8_t clear, bool matcap = false) const;
    void SetDecensored(uint64_t src_pso, uint8_t clear, CodeBlob ps);
    void SetRfx(uint64_t key, CodeBlob ps); // key: ClearedKey(src_pso, clear) | matcap << 62
    void Forget(uint64_t src_pso);

private:
    mutable std::mutex decensor_mutex_;
    std::unordered_map<uint64_t, CodeBlob> decensor_;
    mutable std::mutex rfx_mutex_;
    std::unordered_map<uint64_t, CodeBlob> rfx_;
};
extern RfxPatchedPsStore g_patched_ps;
