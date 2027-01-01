#pragma once
// Decensor rests while the game draws its character menu: at the weapon zoom the game hides the character through
// the fade decensor removes. The menu is known by its backdrop mesh, a small draw (draw_claim.cpp
// RunSmallMeshOverrides).
#include <atomic>
#include <cstdint>
#include "../addon/settings.h"
#include "../core/frame_clock.h"

constexpr uint32_t kMenuBackdropMesh = 0x7017fed2;
constexpr uint32_t kMenuBackdropIndices = 150;

class DecensorRest {
public:
    void MenuDrawn() { menu_frame_.store(g_frame_id, std::memory_order_relaxed); }
    // This frame or the one before: the backdrop's draw can be recorded after the character's.
    bool InMenu() const
    {
        const uint32_t seen = menu_frame_.load(std::memory_order_relaxed);
        return seen && g_frame_id - seen <= 1;
    }

private:
    std::atomic<uint32_t> menu_frame_{ 0 };
};
inline DecensorRest g_decensor_rest;

inline bool DecensorOn()
{
    return g_settings.decensor && !g_decensor_rest.InMenu();
}

// What a character's pixel shader is drawn without, each on its own: the decensor's work, and the way characters
// dissolve near the camera (no_fade of mira-camera.ini). Every combination is a variant of the pipeline.
enum ClearBits : uint8_t { kClearCensor = 1, kClearFade = 2 };
constexpr unsigned kClearKinds = 3; // 1 to 3
// kClearFade now, and whether the settings ask for it at some time: once a frame from the engine's camera (mira.cpp).
inline std::atomic<uint8_t> g_fade_now{ 0 }, g_fade_watched{ 0 };
// How many pixel shaders are cleared of it, and how many have it and were left: for the control channel (mira.cpp).
void ReportNearFade(unsigned cleared, unsigned left);
inline uint8_t ClearNow()
{
    return (uint8_t)((DecensorOn() ? kClearCensor : 0) | g_fade_now.load(std::memory_order_relaxed));
}
// At some time in this session: character shaders are to be known, and what takes long to be made ahead.
inline uint8_t ClearWatched()
{
    return (uint8_t)((g_settings.decensor ? kClearCensor : 0) | g_fade_watched.load(std::memory_order_relaxed));
}
