// present_mod_load.cpp -- see present_mod_load.h.
#include "../addon_common.h"
#include "../addon/addon.h"
#include "../mods/port_section.h"
#include "present_mod_load.h"
#include "../hud/wwmi_ui.h"
#include "../textures/tex_place.h"
#include "../textures/mod_texture_store.h"
#include "../textures/tex_defer.h"
#include "../migoto/port_api.h"
#include "present_toggles.h"

using namespace reshade::api;

ModTexturesLoad g_mod_textures_load;

void ModTexturesLoad::Tick()
{
    if (started_) {
        g_wwmi_ui.Tick();
        const size_t described = g_mod_textures.Resources().size();
        const unsigned shared = g_tex_defer.Shared(); // those got a texture that is described already
        g_mod_textures.SubstantiateWclResources();
        if (g_mod_textures.Resources().size() > described || shared != shared_) {
            shared_ = shared;
            g_tex_place.ApplyQueued();
            if (g_present_toggles.skip_engine_tick)
                g_tex_place.RetryMissed("new mod textures described");
            else
                g_tex_place.RetryMissedBetweenPasses("new mod textures described");
        }
    }
    if (!started_) {
        started_ = true;
        PortApi::Load(g_addon.wwmi_dir.c_str());
        g_mod_textures.LoadTextureOverrides(); // the SRV heap, sized from what their engine declared
        {
            const unsigned h = PortApi::GameConstantBufferHash(kDx11SkeletonCbByteWidth);
            logger::write("PORT-LEAF skeleton CB: ByteWidth=%u -> hash=%08x %s", kDx11SkeletonCbByteWidth, h,
                h == 0xf02baf77u ? "(matches WWMI MarkBoneDataCB)" : "*** MISMATCH: WWMI expects f02baf77 ***");
        }
        logger::write("PORT-GAP: bare `ps`/`vs` shader-filter operands evaluate to 0 -- their "
                      "process_shader_filter needs a bound-shader leaf we do not have yet");
    }
}
