// Run the real background DXIL patch path with a minimal clone. No game device is used.
#include "../../reshade_addon/rabbitfx/regex_patch.h"
#include <cassert>
#include <chrono>
#include <thread>

void TestMaskQueue(const void* data, size_t size)
{
    using namespace reshade::api;
    constexpr uint64_t pso = 0x123;
    constexpr uint64_t hash = 23;
    shader_desc ps{};
    ps.code = data;
    ps.code_size = size;
    blend_desc blend{};
    pipeline_subobject subs[] = { { pipeline_subobject_type::pixel_shader, 1, &ps },
        { pipeline_subobject_type::blend_state, 1, &blend } };
    g_pso_clones.Store(pso, {}, 2, subs);
    std::vector<RegexDxilSrv> srvs;
    uint64_t patched_hash = 0;
    assert(!g_mask_patch.Patched(hash, false, &srvs, &patched_hash, 118, pso));
    assert(!g_mask_patch.Planned(hash));
    assert(!g_mask_patch.Patched(hash, false, &srvs, &patched_hash, 119, pso));
    assert(g_mask_patch.Planned(hash));
    CodeBlob patched;
    for (int i = 0; i < 500 && !patched; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        patched = g_mask_patch.Patched(hash, false, &srvs, &patched_hash, 119, pso);
    }
    g_mask_patch.Stop();
    assert(patched && patched_hash && srvs.size() == 1 && srvs[0].declared == 119 && srvs[0].placed == 1);
    assert(!g_regex_patch.Planned(hash));
}
