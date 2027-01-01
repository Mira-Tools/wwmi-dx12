#pragma once
// The game's calls that bind buffers by address: vertex and index buffers, and the ones of root parameters.
//
// ReShade has events for them, but looks every address up before, in a tree of all buffers of the game and under a lock
// that all recording threads share. With a dozen of them for a draw that was most of what a draw costs here that no Mod
// has anything to do with, and hardly any of the buffers is ever asked about. So the calls are taken from the command
// list that ReShade gives the game, and only the address is written down; BoundBuffer looks for its buffer when somebody
// wants it.
//
// Every list gets a copy of its table of functions with these replaced. Where ReShade's list does not look as expected,
// its events are used.
#include <reshade.hpp>

namespace BindCalls {
void Register(); // before the game has any list
// Every list has its own functions back. Before the code is unloaded.
void GiveBack();
bool Taken(); // for the overlay and the log
} // namespace BindCalls
