// Run the real background DXIL patch path with a minimal clone. No game device is used.
#include "../../reshade_addon/rabbitfx/regex_patch.h"
#include <cassert>
#include <chrono>
#include <thread>

static void TestQueue(const void* data, size_t size, bool star)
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
    auto& store = star ? g_star_patch : g_mask_patch;
    const unsigned slot = star ? kStarBaseSlot : 119;
    assert(!store.Patched(hash, false, &srvs, &patched_hash, 118, pso));
    assert(!store.Planned(hash));
    assert(!store.Patched(hash, false, &srvs, &patched_hash, slot, pso));
    assert(store.Planned(hash));
    CodeBlob patched;
    for (int i = 0; i < 500 && !patched; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        patched = store.Patched(hash, false, &srvs, &patched_hash, slot, pso);
    }
    if (patched && !star) {
        // Its Mod is switched off: the patch is gone at once, and is not made again for a plan without the group. On
        // again it is there in the same moment, without a compiler.
        const std::wstring off = L"shaderregex_test";
        store.Switched({ off });
        assert(!store.Planned(hash));
        store.Switched({});
        assert(store.Planned(hash));
        uint64_t again = 0;
        srvs.clear();
        assert(store.Patched(hash, false, &srvs, &again, slot, pso) == patched && again == patched_hash);
    }
    store.Stop();
    if (!patched) fprintf(stderr, "%s\n", store.Report().c_str());
    assert(patched && patched_hash && srvs.size() == (star ? 2u : 1u) && srvs[0].declared == slot);
    if (star) {
        assert(srvs[1].declared == kStarBlueSlot && srvs[0].placed + 1 == srvs[1].placed);
        printf("Loaded star rule, background patch t116/t117 -> t%u/t%u\n", srvs[0].placed, srvs[1].placed);
    } else {
        assert(srvs[0].placed == 1);
    }
    assert(!g_regex_patch.Planned(hash));
}

void TestMaskQueue(const void* data, size_t size) { TestQueue(data, size, false); }
void TestStarQueue(const void* data, size_t size) { TestQueue(data, size, true); }
