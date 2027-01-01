#pragma once

// Mods loaded from their engine's parse: the texture overrides.
class ModTexturesLoad {
public:
    void Tick();

private:
    bool started_ = false;
    unsigned shared_ = 0; // TexDefer::Shared as last seen
};
extern ModTexturesLoad g_mod_textures_load;
