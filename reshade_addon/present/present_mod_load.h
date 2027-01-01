#pragma once

// Mods loaded from their engine's parse: the texture overrides.
class ModTexturesLoad {
public:
    void Tick();

private:
    bool started_ = false;
};
extern ModTexturesLoad g_mod_textures_load;
