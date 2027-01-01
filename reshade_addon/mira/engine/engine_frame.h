#pragma once
// The engine's frame as its Mira modules see it, called by PortApi::PresentPre and PresentPost (port_api.cpp) under
// the engine lock. A redraw for a generated frame is none of their business.

namespace MiraPort {

void FrameBegin(); // the engine's time is this frame's, `frame_number` is still the one the draws before read
void FrameInput(); // pressed keys were dispatched, their presets not applied yet
void FrameEnd(); // after the last list of the frame
void Shutdown(); // takes the engine lock: this code is about to be unloaded

// The Mods are to stay out of the picture, by mira-options.ini's key or the control channel. For the thread that steps,
// which is the one that changes it.
bool ModsHidden();

} // namespace MiraPort
