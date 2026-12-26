#pragma once
#include "dx12_wrap.h"
#include <algorithm>

namespace MigotoPort {

// The D3D11 buffer occupies ByteWidth bytes at its published VA. Its backing
// allocation may contain other game constants, or 256-byte alignment padding.
struct BufferRange {
    UINT64 offset = 0;
    UINT64 size = 0;
};

inline BufferRange BufferBytes(const WrapResource* w)
{
    if (!w || w->dim != D3D11_RESOURCE_DIMENSION_BUFFER) return {};
    const UINT64 bytes = static_cast<const WrapBuffer*>(w)->desc.ByteWidth;
    if (!w->dx12) return { 0, w->heap_type == D3D12_HEAP_TYPE_READBACK ? bytes : 0 };
    const UINT64 capacity = w->dx12->GetDesc().Width;
    const UINT64 base = w->gpu_va ? w->dx12->GetGPUVirtualAddress() : 0;
    if (w->gpu_va < base || w->gpu_va - base >= capacity) return {};
    const UINT64 offset = w->gpu_va - base;
    return { offset, (std::min)(bytes, capacity - offset) };
}

inline bool BufferView(const WrapResource* w, UINT offset, D3D12_GPU_VIRTUAL_ADDRESS& address, UINT& bytes)
{
    if (!w || !w->dx12) return false;
    const BufferRange range = BufferBytes(w);
    if (offset >= range.size) return false;
    address = (w->gpu_va ? w->gpu_va : w->dx12->GetGPUVirtualAddress()) + offset;
    bytes = (UINT)(range.size - offset);
    return true;
}

} // namespace MigotoPort
