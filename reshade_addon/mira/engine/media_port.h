#pragma once
// The sounds and videos of scripts (Mira/MediaScript.h, the engine's qaqr/docs/media.md) in the add-on's frame.
//
// On Direct3D 11 the draw that first binds a video in a frame gets its picture. Here draws are recorded on several
// threads, and a texture that replaces one of the game's lies in the game's descriptor heaps, where nothing asks for
// it again. So what binds a video only leaves word, and once a frame, in the add-on's own list at present, every video
// that was looked at gets the picture of that moment. The next frame draws with it.
#include <cstdint>
#include <vector>

struct ID3D12Resource;
class CommandListCommand;

namespace MiraPort {
void MediaFrame(); // under the engine lock, after the last list of the frame
void MediaPause(); // instead of it while the add-on is switched off; takes the lock
bool Sounds(const CommandListCommand* command); // plays, stops or changes a sound
}

// ---- What the add-on tells it (../media.cpp) ----
namespace MiraDx12 {
// GetTickCount64() when a draw last had this texture, by whichever way it got there.
uint64_t LastDrawn(ID3D12Resource* texture);
std::vector<char> VideoMipsShader();
} // namespace MiraDx12
