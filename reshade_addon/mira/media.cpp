// What the sounds and videos of scripts need of the add-on (engine/media_port.h).
#include "engine/media_port.h"
#include "../addon/addon.h"
#include "../mods/wwmi_runtime.h"
#include "../textures/mod_texture_store.h"

namespace MiraDx12 {

uint64_t LastDrawn(ID3D12Resource* texture)
{
    g_mod_textures.SetTouch(true); // the texture budget has it off where it does not collect
    return g_mod_textures.LastUse(g_mod_textures.IndexOf(texture));
}

std::vector<char> VideoMipsShader()
{
    const auto code = WwmiReadFile((g_addon.cso_dir + L"\\VideoMips.cso").c_str());
    return { code.begin(), code.end() };
}

} // namespace MiraDx12
