# What the game binds

Every draw of the add-on starts from what the game had bound, so all of the game's binds are written down per command list (`CmdBlock` in `hooks/command_list_registry.h`). Nearly all of them belong to draws no Mod has anything to do with.

## Buffers

ReShade has events for vertex buffers, index buffers and root constant buffers, but before it raises one it looks the address up in a tree of all buffers of the game, under a lock that all recording threads share. With a dozen per draw that was half of what a draw without a Mod cost.

`hooks/bind_calls.cpp` takes the calls themselves. Every command list that ReShade gives the game gets a copy of its table of functions in which eight are replaced: the six for root buffers, `IASetIndexBuffer` and `IASetVertexBuffers`. Each calls ReShade's and writes the address down. No code is patched, and the lists have their own table back before the add-on is unloaded.

* The list is checked once: that its functions lie in ReShade's module, and that it names the native list ReShade names for it. If not, or with `bind_calls=0` in `wwmi_dx12.ini`, the events are used, and the log says `buffers are told by its events`.
* ReShade's own function still runs. Other add-ons that register these events get them as before.

`BoundBuffer::res`, `offset` and `Size` look the buffer up when they are first read, in `ResourceTracker::Holding`. It remembers them per thread until a buffer comes or goes in the same 16 MB of addresses ([draws.md](draws.md)).

## Our own objects

`dx12_wrap.cpp` tells which wrapper an interface pointer of the engine belongs to by its table of functions: all objects of a class share it, and no other class has it. There is no map of the objects and no lock.
